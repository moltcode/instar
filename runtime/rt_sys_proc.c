#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_proc_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// Managed processes and PTYs share 128 slots (~18.4 KiB). Each reader uses
// a 16 KiB input chunk (at most 2 MiB across all readers).

// Child process ownership invariant:
//   Every spawned child process or PTY runs in its own process group (pgid == pid)
//   and registers an RtExitHook on the owning Instar actor so actor exit or crash
//   immediately kills (-pgid, SIGKILL) and reaps the child group.

RtSysProc g_procs[RT_SYS_MAX_PROCS];

static pthread_once_t g_sigpipe_once = PTHREAD_ONCE_INIT;
static void sys_ignore_sigpipe(void) {
    (void)signal(SIGPIPE, SIG_IGN);
}

SysStdinHandle *sys_stdin_new(int fd) {
    pthread_once(&g_sigpipe_once, sys_ignore_sigpipe);
#ifdef F_SETNOSIGPIPE
    (void)fcntl(fd, F_SETNOSIGPIPE, 1);
#endif
    SysStdinHandle *h = (SysStdinHandle *)calloc(1, sizeof(SysStdinHandle));
    h->fd = fd;
    h->refs = 1;
    return h;
}

SysStdinHandle *sys_stdin_retain_locked(SysStdinHandle *h) {
    if (h) h->refs++;
    return h;
}

void sys_stdin_release(SysStdinHandle *h) {
    if (!h) return;
    int fd_to_close = -1;
    bool do_free = false;
    pthread_mutex_lock(&g_sys_mu);
    h->refs--;
    if (h->refs <= 0) {
        fd_to_close = h->fd;
        h->fd = -1;
        do_free = true;
    }
    pthread_mutex_unlock(&g_sys_mu);
    if (fd_to_close >= 0) close(fd_to_close);
    if (do_free) free(h);
}

void sys_release_proc_slot_on_sched(int idx, int64_t expected_id) {
    if (idx < 0 || idx >= RT_SYS_MAX_PROCS) return;
    pthread_t th = 0;
    bool join_th = false;
    bool matched = false;
    uint64_t hk = 0;
    uint64_t owner = 0;
    SysStdinHandle *in_h = NULL;
    LmHeap *th_heap = NULL;

    pthread_mutex_lock(&g_sys_mu);
    RtSysProc *p = &g_procs[idx];
    if (p->active && p->reaped && !p->releasing && (expected_id == 0 || p->id == expected_id)) {
        matched = true;
        p->releasing = true;
        th = p->thread;
        join_th = p->thread_started;
        p->thread_started = false;
        in_h = p->in_h;
        p->in_h = NULL;
        hk = p->hook_id;
        p->hook_id = 0;
        owner = p->owner_pid;
        th_heap = p->tagger_heap;
        p->tagger_heap = NULL;
        p->tagger = VUNIT;
    }
    pthread_mutex_unlock(&g_sys_mu);
    if (!matched) return;

    if (th_heap) lm_heap_destroy(th_heap);
    if (join_th) pthread_join(th, NULL);
    sys_stdin_release(in_h);

    int fd_out = -1, fd_err = -1;
    pthread_mutex_lock(&g_sys_mu);
    fd_out = g_procs[idx].stdout_fd; g_procs[idx].stdout_fd = -1;
    fd_err = g_procs[idx].stderr_fd; g_procs[idx].stderr_fd = -1;
    g_procs[idx].releasing = false;
    g_procs[idx].active = false;
    pthread_mutex_unlock(&g_sys_mu);

    if (fd_out >= 0) close(fd_out);
    if (fd_err >= 0) close(fd_err);

    if (hk) {
        rt_remove_exit_hook_pid(owner, hk);
    }
}

int sys_decode_wait_status(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
}

int sys_find_proc_by_id_locked(int64_t id) {
    for (int i = 0; i < RT_SYS_MAX_PROCS; i++) {
        if (g_procs[i].active && g_procs[i].id == id) return i;
    }
    return -1;
}

void sys_kill_and_reap_proc(int idx, int64_t expected_id) {
    pid_t pid = -1;
    SysStdinHandle *in_h = NULL;
    pthread_t th = 0;
    bool join_th = false;
    LmHeap *th_heap = NULL;

    pthread_mutex_lock(&g_sys_mu);
    RtSysProc *p = &g_procs[idx];
    if (!p->active || p->releasing || (expected_id != 0 && p->id != expected_id)) {
        pthread_mutex_unlock(&g_sys_mu);
        return;
    }
    p->stopping = true;
    p->releasing = true;
    pid = p->os_pid;
    in_h = p->in_h;
    p->in_h = NULL;
    th = p->thread;
    join_th = p->thread_started;
    p->thread_started = false;
    p->hook_id = 0;
    th_heap = p->tagger_heap;
    p->tagger_heap = NULL;
    p->tagger = VUNIT;
    pthread_mutex_unlock(&g_sys_mu);

    if (th_heap) lm_heap_destroy(th_heap);

    // Kill process group first so reader pipes/PTY hit EOF/POLLHUP, then join reader
    // thread BEFORE closing FDs so no FD number can be reused mid-poll/read.
    if (pid > 0) {
        (void)kill(-pid, SIGKILL);
        (void)kill(pid, SIGKILL);
    }
    sys_stdin_release(in_h);
    if (join_th) pthread_join(th, NULL);

    int fd_out = -1, fd_err = -1;
    pthread_mutex_lock(&g_sys_mu);
    fd_out = g_procs[idx].stdout_fd; g_procs[idx].stdout_fd = -1;
    fd_err = g_procs[idx].stderr_fd; g_procs[idx].stderr_fd = -1;
    if (!g_procs[idx].reaped && pid > 0) {
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        g_procs[idx].reaped = true;
        if (g_active_sources > 0) g_active_sources--;
    }
    g_procs[idx].releasing = false;
    g_procs[idx].active = false;
    pthread_mutex_unlock(&g_sys_mu);

    if (fd_out >= 0) close(fd_out);
    if (fd_err >= 0) close(fd_err);
}

void sys_proc_owner_exit_hook(void *ud, V exiting_pid, V reason) {
    (void)exiting_pid;
    (void)reason;
    int64_t hid = (int64_t)(intptr_t)ud;
    int idx = -1;
    pthread_mutex_lock(&g_sys_mu);
    idx = sys_find_proc_by_id_locked(hid);
    pthread_mutex_unlock(&g_sys_mu);
    if (idx >= 0) sys_kill_and_reap_proc(idx, hid);
}

void *sys_proc_reader_main(void *arg) {
    int idx = (int)(intptr_t)arg;
    uint8_t buf[16384];

    pthread_mutex_lock(&g_sys_mu);
    bool is_pty = g_procs[idx].is_pty;
    SysStdinHandle *pty_h = is_pty ? sys_stdin_retain_locked(g_procs[idx].in_h) : NULL;
    int64_t hid = g_procs[idx].id;
    uint64_t owner = g_procs[idx].owner_pid;
    pid_t ospid = g_procs[idx].os_pid;
    pthread_mutex_unlock(&g_sys_mu);
    bool pty_eof = false;

    for (;;) {
        pthread_mutex_lock(&g_sys_mu);
        bool stopping = g_procs[idx].stopping;
        int fd0 = is_pty ? ((pty_h && !pty_eof) ? pty_h->fd : -1) : g_procs[idx].stdout_fd;
        int fd1 = is_pty ? -1 : g_procs[idx].stderr_fd;
        pthread_mutex_unlock(&g_sys_mu);

        if (stopping || (fd0 < 0 && fd1 < 0)) break;

        struct pollfd pfds[2];
        int nfds = 0;
        int map[2] = {0, 0};
        if (fd0 >= 0) { pfds[nfds].fd = fd0; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; map[nfds++] = 0; }
        if (fd1 >= 0) { pfds[nfds].fd = fd1; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; map[nfds++] = 1; }

        int pr = poll(pfds, (nfds_t)nfds, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            if (is_pty && ospid > 0) {
                int st = 0;
                pid_t w = waitpid(ospid, &st, WNOHANG);
                if (w == ospid) {
                    pthread_mutex_lock(&g_sys_mu);
                    g_procs[idx].reaped = true;
                    if (g_active_sources > 0) g_active_sources--;
                    bool was_stopping = g_procs[idx].stopping;
                    pthread_mutex_unlock(&g_sys_mu);
                    if (!was_stopping) {
                        RtSysEvent *ev = (RtSysEvent *)calloc(1, sizeof(RtSysEvent));
                        ev->kind = SYS_EV_PTY_EXIT;
                        ev->slot_idx = idx;
                        ev->handle_id = hid;
                        ev->target_pid = owner;
                        ev->exit_code = sys_decode_wait_status(st);
                        sys_post_event(ev);
                    }
                    sys_stdin_release(pty_h);
                    return NULL;
                }
            }
            continue;
        }

        for (int k = 0; k < nfds; k++) {
            if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t n = read(pfds[k].fd, buf, sizeof(buf));
            if (n > 0) {
                RtSysEvent *ev = (RtSysEvent *)calloc(1, sizeof(RtSysEvent));
                ev->kind = is_pty ? SYS_EV_PTY_DATA : (map[k] == 0 ? SYS_EV_PROC_STDOUT : SYS_EV_PROC_STDERR);
                ev->slot_idx = idx;
                ev->handle_id = hid;
                ev->target_pid = owner;
                ev->bytes = (uint8_t *)malloc((size_t)n);
                memcpy(ev->bytes, buf, (size_t)n);
                ev->len = (size_t)n;
                sys_post_event(ev);
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                if (is_pty) {
                    pty_eof = true;
                } else {
                    int close_fd = -1;
                    pthread_mutex_lock(&g_sys_mu);
                    if (map[k] == 0 && g_procs[idx].stdout_fd >= 0) {
                        close_fd = g_procs[idx].stdout_fd;
                        g_procs[idx].stdout_fd = -1;
                    } else if (map[k] == 1 && g_procs[idx].stderr_fd >= 0) {
                        close_fd = g_procs[idx].stderr_fd;
                        g_procs[idx].stderr_fd = -1;
                    }
                    pthread_mutex_unlock(&g_sys_mu);
                    if (close_fd >= 0) close(close_fd);
                }
            }
        }
    }

    sys_stdin_release(pty_h);

    int st = 0;
    bool emit_exit = false;
    pthread_mutex_lock(&g_sys_mu);
    bool already = g_procs[idx].reaped;
    pthread_mutex_unlock(&g_sys_mu);

    if (!already && ospid > 0) {
        while (waitpid(ospid, &st, 0) < 0 && errno == EINTR) {}
    }

    pthread_mutex_lock(&g_sys_mu);
    if (!g_procs[idx].reaped) {
        g_procs[idx].reaped = true;
        if (g_active_sources > 0) g_active_sources--;
    }
    emit_exit = !g_procs[idx].stopping;
    pthread_mutex_unlock(&g_sys_mu);

    if (emit_exit) {
        RtSysEvent *ev = (RtSysEvent *)calloc(1, sizeof(RtSysEvent));
        ev->kind = is_pty ? SYS_EV_PTY_EXIT : SYS_EV_PROC_EXIT;
        ev->slot_idx = idx;
        ev->handle_id = hid;
        ev->target_pid = owner;
        ev->exit_code = sys_decode_wait_status(st);
        sys_post_event(ev);
    }
    return NULL;
}

void sys_proc_roots_locked(uint64_t only_pid) {
    (void)only_pid;
}

bool sys_proc_event_tagger_locked(const RtSysEvent *ev, LmHeap *dst_heap, V *tagger) {
    int idx = ev->slot_idx;
    if (idx < 0 || idx >= RT_SYS_MAX_PROCS || !g_procs[idx].active ||
        g_procs[idx].stopping || g_procs[idx].id != ev->handle_id) return false;
    if (dst_heap && g_procs[idx].tagger.kind != V_UNIT) {
        *tagger = lm_copy_to_heap(dst_heap, g_procs[idx].tagger);
    } else {
        *tagger = VUNIT;
    }
    return true;
}

void sys_proc_cleanup_all(void) {
    for (int i = 0; i < RT_SYS_MAX_PROCS; i++) {
        sys_kill_and_reap_proc(i, 0);
    }
}
