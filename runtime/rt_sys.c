#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_internal.h"
#include <stdlib.h>
#include <unistd.h>

// Thread-Safe External Event Queue (background I/O threads -> target home_worker)
// Background pthreads NEVER touch V heap objects; V construction runs strictly
// on target's owning scheduler worker inside rt_sys_drain_events().

#define RT_SYS_MAX_EVENTS      4096
#define RT_SYS_MAX_EVENT_BYTES (16ULL * 1024ULL * 1024ULL)

pthread_mutex_t g_sys_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_ev_count = 0;
static size_t g_ev_bytes = 0;

int64_t g_next_sys_id = 1;
int g_active_sources = 0;

static void sys_event_free(RtSysEvent *ev) {
    if (!ev) return;
    free(ev->bytes);
    free(ev->path);
    free(ev);
}

bool sys_live_owner(V pid, uint64_t *out) {
    *out = (uint64_t)pid.i;
    return pid.kind == V_PID && rt_pid_is_alive_raw(*out);
}

bool sys_post_event(RtSysEvent *ev) {
    RtEngine *eng = rt_engine;
    if (!eng) {
        sys_event_free(ev);
        return false;
    }

    int hw = rt_pid_home_worker(ev->target_pid);
    if (hw < 0 || hw >= (int)eng->worker_count)
        hw = 0;
    RtSched *dst_w = &eng->workers[hw];

    pthread_mutex_lock(&g_sys_mu);
    if (g_ev_count >= RT_SYS_MAX_EVENTS || g_ev_bytes + ev->len > RT_SYS_MAX_EVENT_BYTES) {
        if (ev->kind != SYS_EV_PROC_EXIT && ev->kind != SYS_EV_PTY_EXIT) {
            pthread_mutex_unlock(&g_sys_mu);
            sys_event_free(ev);
            return false;
        }
    }
    g_ev_count++;
    g_ev_bytes += ev->len;
    pthread_mutex_unlock(&g_sys_mu);

    ev->next = NULL;
    pthread_mutex_lock(&dst_w->wake_mu);
    if (dst_w->sys_ev_tail) dst_w->sys_ev_tail->next = ev;
    else dst_w->sys_ev_head = ev;
    dst_w->sys_ev_tail = ev;
    atomic_store_explicit(&dst_w->wake_hint, true, memory_order_release);
    pthread_mutex_unlock(&dst_w->wake_mu);

    if (dst_w->wake_pipe[1] >= 0) {
        char b = 1;
        (void)write(dst_w->wake_pipe[1], &b, 1);
    }
    return true;
}

void rt_sys_roots(void) {
    // Tagger closures are isolated inside per-source tagger_heap instances.
}

void rt_sys_actor_roots(InstarProc *p) {
    (void)p;
}

bool rt_sys_has_pending(void) {
    pthread_mutex_lock(&g_sys_mu);
    bool has = (g_active_sources > 0 || g_ev_count > 0);
    pthread_mutex_unlock(&g_sys_mu);
    return has;
}

static V sys_build_event_val(const RtSysEvent *ev) {
    switch (ev->kind) {
    case SYS_EV_PROC_STDOUT: {
        V args[2] = { vi(ev->handle_id), v_bytes(ev->bytes ? ev->bytes : (const uint8_t *)"", ev->len) };
        return tag("ProcStdout", 2, args);
    }
    case SYS_EV_PROC_STDERR: {
        V args[2] = { vi(ev->handle_id), v_bytes(ev->bytes ? ev->bytes : (const uint8_t *)"", ev->len) };
        return tag("ProcStderr", 2, args);
    }
    case SYS_EV_PROC_EXIT: {
        V args[2] = { vi(ev->handle_id), vi(ev->exit_code) };
        return tag("ProcExited", 2, args);
    }
    case SYS_EV_PTY_DATA: {
        V args[2] = { vi(ev->handle_id), v_bytes(ev->bytes ? ev->bytes : (const uint8_t *)"", ev->len) };
        return tag("PtyData", 2, args);
    }
    case SYS_EV_PTY_EXIT: {
        V args[2] = { vi(ev->handle_id), vi(ev->exit_code) };
        return tag("PtyExited", 2, args);
    }
    case SYS_EV_FS_CHANGED: {
        V args[3] = {
            vi(ev->handle_id),
            rt_text(ev->path ? ev->path : "", ev->path ? strlen(ev->path) : 0),
            vs(ev->change_kind ? ev->change_kind : "modified"),
        };
        return tag("FsChanged", 3, args);
    }
    }
    return VUNIT;
}

void rt_sys_drain_events(void) {
    RtSched *w = rt_sched;
    if (!w) return;
    for (;;) {
        pthread_mutex_lock(&w->wake_mu);
        RtSysEvent *ev = w->sys_ev_head;
        if (ev) {
            atomic_store_explicit(&w->is_idle, false, memory_order_seq_cst);
            atomic_fetch_add_explicit(&w->engine->activity_epoch, 1U, memory_order_seq_cst);
            w->sys_ev_head = ev->next;
            if (!w->sys_ev_head) w->sys_ev_tail = NULL;
        }
        pthread_mutex_unlock(&w->wake_mu);
        if (!ev) break;

        pthread_mutex_lock(&g_sys_mu);
        if (g_ev_count > 0) g_ev_count--;
        if (g_ev_bytes >= ev->len) g_ev_bytes -= ev->len;
        else g_ev_bytes = 0;
        pthread_mutex_unlock(&g_sys_mu);

        InstarProc *target_lp = rt_lookup_local(v_pid_make(ev->target_pid));
        LmHeap *dst_heap = target_lp ? target_lp->heap : NULL;
        int64_t before = target_lp ? lm_heap_live_bytes(dst_heap) : 0;

        V tagger = VUNIT;
        pthread_mutex_lock(&g_sys_mu);
        bool valid_source;
        if (ev->kind == SYS_EV_FS_CHANGED) {
            valid_source = sys_watch_event_tagger_locked(ev, dst_heap, &tagger);
        } else {
            valid_source = sys_proc_event_tagger_locked(ev, dst_heap, &tagger);
        }
        pthread_mutex_unlock(&g_sys_mu);

        if (valid_source) {
            if (target_lp) {
                // Nothing here may allocate in the owner's heap: a collection from this stack
                // can't see what the owner still uses. So the event is made in a heap of its own.
                LmHeap *event_heap = lm_heap_new(LM_ALLOC_HEAP, 0);
                LmHeap *prev_h = lm_set_heap(event_heap);
                rt_queue_event(target_lp, tagger, sys_build_event_val(ev));
                lm_set_heap(prev_h);
                lm_heap_destroy(event_heap);
                rt_charge_arrived(target_lp, lm_heap_live_bytes(target_lp->heap) - before);
            }

            if (ev->kind == SYS_EV_PROC_EXIT || ev->kind == SYS_EV_PTY_EXIT) {
                sys_release_proc_slot_on_sched(ev->slot_idx, ev->handle_id);
            }
        }
        sys_event_free(ev);
    }
}

void rt_sys_cleanup_all(void) {
    sys_proc_cleanup_all();
    sys_watch_cleanup_all();
    sys_fs_fd_cleanup_all();

    RtEngine *eng = rt_engine;
    if (eng) {
        for (uint16_t i = 0; i < eng->worker_count; i++) {
            RtSched *w = &eng->workers[i];
            pthread_mutex_lock(&w->wake_mu);
            RtSysEvent *ev = w->sys_ev_head;
            w->sys_ev_head = w->sys_ev_tail = NULL;
            pthread_mutex_unlock(&w->wake_mu);
            while (ev) {
                RtSysEvent *nx = ev->next;
                sys_event_free(ev);
                ev = nx;
            }
        }
    }
    pthread_mutex_lock(&g_sys_mu);
    g_ev_count = 0;
    g_ev_bytes = 0;
    g_active_sources = 0;
    pthread_mutex_unlock(&g_sys_mu);
}
