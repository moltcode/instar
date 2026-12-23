#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#define _DEFAULT_SOURCE
#include "rt_internal.h"
#include <sched.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Extension Profile B: Two-Version Compiled Hot Code Upgrade
// ---------------------------------------------------------------------------

typedef struct RtCodeVersion {
    int version;
    InstarFn handler;
    RtUpgradeFn migrate_fn;
    int actor_refs;
    int closure_refs;
    bool loaded;
} RtCodeVersion;

typedef struct RtCodePin {
    uint64_t pin_id;
    int version;
    struct RtCodePin *next;
} RtCodePin;

typedef struct RtCodeActor {
    RtCodeModule *mod;
    uint64_t proc_pid;
    int running_version;
    struct RtCodeActor *prev;
    struct RtCodeActor *next;
} RtCodeActor;

struct RtCodeModule {
    _Atomic uint32_t busy;
    int refs; // the host's, until rt_code_module_destroy, and one for each actor
    char *name;
    RtCodeVersion slots[2];
    int current_idx;
    RtCodePin *pins;
    uint64_t next_pin_id;
    RtCodeActor *actors;
};

static inline void mod_lock(RtCodeModule *m) {
    uint32_t exp = 0;
    while (!atomic_compare_exchange_weak_explicit(&m->busy, &exp, 1U,
                                                  memory_order_acquire, memory_order_relaxed)) {
        exp = 0;
        sched_yield();
    }
}

static inline void mod_unlock(RtCodeModule *m) {
    atomic_store_explicit(&m->busy, 0U, memory_order_release);
}

static int mod_find_version(RtCodeModule *mod, int ver) {
    for (int i = 0; i < 2; i++) {
        if (mod->slots[i].loaded && mod->slots[i].version == ver) return i;
    }
    return -1;
}

static int mod_total_refs(const RtCodeVersion *v) {
    return v->actor_refs + v->closure_refs;
}

static void mod_maybe_unload_old(RtCodeModule *mod) {
    int old_idx = 1 - mod->current_idx;
    if (mod->slots[old_idx].loaded && mod_total_refs(&mod->slots[old_idx]) == 0) {
        mod->slots[old_idx].loaded = false;
        mod->slots[old_idx].handler = NULL;
        mod->slots[old_idx].migrate_fn = NULL;
    }
}

RtCodeModule *rt_code_module_create(const char *name, int version, InstarFn handler) {
    RtCodeModule *mod = (RtCodeModule *)calloc(1, sizeof(RtCodeModule));
    atomic_init(&mod->busy, 0U);
    mod->refs = 1;
    mod->name = strdup(name ? name : "module");
    mod->slots[0].version = version;
    mod->slots[0].handler = handler;
    mod->slots[0].loaded = true;
    mod->current_idx = 0;
    return mod;
}

// Call with the module locked. Gives the lock back.
static void mod_release(RtCodeModule *mod) {
    bool last = --mod->refs == 0;
    mod_unlock(mod);
    if (!last) return;
    while (mod->pins) {
        RtCodePin *p = mod->pins;
        mod->pins = p->next;
        free(p);
    }
    free(mod->name);
    free(mod);
}

// Actors still running the module keep it alive until the last of them exits.
void rt_code_module_destroy(RtCodeModule *mod) {
    if (!mod) return;
    mod_lock(mod);
    mod_release(mod);
}

V rt_code_load_version(RtCodeModule *mod, int new_version, InstarFn new_handler, RtUpgradeFn migrate_fn) {
    if (!mod || !new_handler) return rt_err(tag("InvalidModule", 0, NULL));
    mod_lock(mod);
    mod_maybe_unload_old(mod);
    // Actors, pins and migrations find their code by version number, so a number names one handler.
    if (mod_find_version(mod, new_version) >= 0) {
        mod_unlock(mod);
        return rt_err(tag("VersionAlreadyLoaded", 0, NULL));
    }

    int other = 1 - mod->current_idx;
    if (mod->slots[other].loaded && mod_total_refs(&mod->slots[other]) > 0) {
        int pinned_ver = mod->slots[other].version;
        int n = 0;
        for (RtCodeActor *a = mod->actors; a; a = a->next) {
            if (a->running_version == pinned_ver) n++;
        }
        V *pids = n > 0 ? (V *)malloc((size_t)n * sizeof(V)) : NULL;
        int i = 0;
        for (RtCodeActor *a = mod->actors; a && i < n; a = a->next) {
            if (a->running_version == pinned_ver && a->proc_pid != 0) {
                pids[i++] = v_pid_make(a->proc_pid);
            }
        }
        mod_unlock(mod);
        V plist = v_list(i, pids);
        free(pids);
        return rt_err(tag("PreviousVersionStillPinned", 1, &plist));
    }

    mod->slots[other].version = new_version;
    mod->slots[other].handler = new_handler;
    mod->slots[other].migrate_fn = migrate_fn;
    mod->slots[other].actor_refs = 0;
    mod->slots[other].closure_refs = 0;
    mod->slots[other].loaded = true;
    mod->current_idx = other;
    mod_unlock(mod);
    return rt_ok(VUNIT);
}

uint64_t rt_code_pin_closure(RtCodeModule *mod, int version) {
    if (!mod) return 0;
    mod_lock(mod);
    int idx = mod_find_version(mod, version);
    if (idx < 0) {
        mod_unlock(mod);
        return 0;
    }
    mod->slots[idx].closure_refs++;
    RtCodePin *pin = (RtCodePin *)calloc(1, sizeof(RtCodePin));
    pin->pin_id = ++mod->next_pin_id;
    pin->version = version;
    pin->next = mod->pins;
    mod->pins = pin;
    uint64_t id = pin->pin_id;
    mod_unlock(mod);
    return id;
}

void rt_code_unpin_closure(RtCodeModule *mod, uint64_t pin_id) {
    if (!mod || pin_id == 0) return;
    mod_lock(mod);
    RtCodePin **pp = &mod->pins;
    while (*pp) {
        if ((*pp)->pin_id == pin_id) {
            RtCodePin *p = *pp;
            *pp = p->next;
            int idx = mod_find_version(mod, p->version);
            if (idx >= 0 && mod->slots[idx].closure_refs > 0) {
                mod->slots[idx].closure_refs--;
            }
            free(p);
            mod_maybe_unload_old(mod);
            mod_unlock(mod);
            return;
        }
        pp = &(*pp)->next;
    }
    mod_unlock(mod);
}

static void code_actor_on_exit(void *ud, V exiting_pid, V reason) {
    (void)exiting_pid;
    (void)reason;
    RtCodeActor *ca = (RtCodeActor *)ud;
    RtCodeModule *mod = ca->mod;
    mod_lock(mod);
    if (ca->proc_pid != 0) { // 0 when it was killed before it ran
        int idx = mod_find_version(mod, ca->running_version);
        if (idx >= 0 && mod->slots[idx].actor_refs > 0) {
            mod->slots[idx].actor_refs--;
        }
        if (ca->prev) ca->prev->next = ca->next;
        else mod->actors = ca->next;
        if (ca->next) ca->next->prev = ca->prev;
        mod_maybe_unload_old(mod);
    }
    mod_release(mod);
    free(ca);
}

static void code_actor_try_upgrade(RtCodeModule *mod, RtCodeActor *ca, V *state_slot) {
    mod_lock(mod);
    int target_idx = mod->current_idx;
    int target_ver = mod->slots[target_idx].version;
    RtUpgradeFn mig = mod->slots[target_idx].migrate_fn;
    mod_unlock(mod);

    if (target_ver == ca->running_version)
        return;

    bool ok = true;
    V next_state = *state_slot;
    if (mig) {
        next_state = mig(*state_slot, &ok);
    }
    if (ok) {
        mod_lock(mod);
        int cur_t = mod_find_version(mod, target_ver);
        if (cur_t >= 0) {
            int old_idx = mod_find_version(mod, ca->running_version);
            if (old_idx >= 0 && mod->slots[old_idx].actor_refs > 0)
                mod->slots[old_idx].actor_refs--;
            mod->slots[cur_t].actor_refs++;
            ca->running_version = target_ver;
            *state_slot = next_state;
            mod_maybe_unload_old(mod);
        }
        mod_unlock(mod);
    }
}

static V code_actor_loop(V *env, V *args) {
    (void)env;
    RtCodeActor *ca = (RtCodeActor *)v_res_ptr(args[0]);
    RtCodeModule *mod = ca->mod;
    V roots[2] = { args[1], VUNIT }; // [0] = state, [1] = current msg
    RT_GC_PUSH(st_frame, roots, 2);

    InstarProc *self = rt_sched->current;
    mod_lock(mod);
    ca->proc_pid = self->packed_pid;
    int cur_idx = mod->current_idx;
    ca->running_version = mod->slots[cur_idx].version;
    ca->next = mod->actors;
    if (mod->actors) mod->actors->prev = ca;
    mod->actors = ca;
    mod->slots[cur_idx].actor_refs++;
    mod_unlock(mod);

    self->pinned_versions = 1;
    rt_proc_publish_snap(self);

    for (;;) {
        code_actor_try_upgrade(mod, ca, &roots[0]);

        int sel = -1;
        roots[1] = rt_receive(-1, NULL, NULL, &sel);

        code_actor_try_upgrade(mod, ca, &roots[0]);

        mod_lock(mod);
        int run_idx = mod_find_version(mod, ca->running_version);
        InstarFn handler = run_idx >= 0 ? mod->slots[run_idx].handler : NULL;
        mod_unlock(mod);

        V hargs[2] = { roots[0], roots[1] };
        roots[1] = VUNIT;
        V out = handler ? handler(NULL, hargs) : tag("Stop", 0, NULL);
        if (is_tag(out, "Stop")) {
            RT_GC_POP(st_frame);
            rt_stop();
        }
        if (is_tag(out, "Next") && size(out) >= 1) {
            roots[0] = at(out, 0);
        }
        rt_poll();
    }
}

V rt_code_spawn(RtCodeModule *mod, V init_state) {
    if (!mod) rt_panic("rt_code_spawn with null module");
    RtCodeActor *ca = (RtCodeActor *)calloc(1, sizeof(RtCodeActor));
    ca->mod = mod;
    mod_lock(mod);
    mod->refs++;
    mod_unlock(mod);
    V args[2] = { v_resource(RT_RES_CODE_MOD, ca), init_state };
    V pid = rt_spawn(false, code_actor_loop, 2, args);
    rt_add_exit_hook_pid((uint64_t)pid.i, code_actor_on_exit, ca);
    return pid;
}

int rt_code_active_versions(RtCodeModule *mod) {
    if (!mod) return 0;
    mod_lock(mod);
    mod_maybe_unload_old(mod);
    int c = 0;
    if (mod->slots[0].loaded) c++;
    if (mod->slots[1].loaded) c++;
    mod_unlock(mod);
    return c;
}

int rt_code_version_refcount(RtCodeModule *mod, int version) {
    if (!mod) return 0;
    mod_lock(mod);
    mod_maybe_unload_old(mod);
    int idx = mod_find_version(mod, version);
    int rc = idx >= 0 ? mod_total_refs(&mod->slots[idx]) : 0;
    mod_unlock(mod);
    return rc;
}

void rt_upgrade_roots(void) {
    // Actor state is stack-rooted directly on each code_actor_loop frame.
}

void rt_upgrade_actor_roots(InstarProc *p) {
    (void)p;
}
