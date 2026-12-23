#ifndef INSTAR_RT_SYS_INTERNAL_H
#define INSTAR_RT_SYS_INTERNAL_H

#include "rt_internal.h"

typedef enum {
    SYS_EV_PROC_STDOUT = 1,
    SYS_EV_PROC_STDERR = 2,
    SYS_EV_PROC_EXIT   = 3,
    SYS_EV_PTY_DATA    = 4,
    SYS_EV_PTY_EXIT    = 5,
    SYS_EV_FS_CHANGED  = 6,
} RtSysEvKind;

typedef struct RtSysEvent {
    RtSysEvKind kind;
    int slot_idx;
    int64_t handle_id;
    uint64_t target_pid;
    uint8_t *bytes;
    size_t len;
    int exit_code;
    char *path;
    const char *change_kind;
    struct RtSysEvent *next;
} RtSysEvent;

// The mutex guards the pending events and both event source tables.
extern pthread_mutex_t g_sys_mu;
extern int64_t g_next_sys_id;
extern int g_active_sources;

#define SYS_ERR_OWNER "owner actor is not running"
// The actor that will receive a source's events. False when it isn't running. The events are
// typed for that actor, so they can never go to the caller instead.
bool sys_live_owner(V pid, uint64_t *out);

bool sys_post_event(RtSysEvent *ev);
bool sys_proc_event_tagger_locked(const RtSysEvent *ev, LmHeap *dst_heap, V *tagger);
bool sys_watch_event_tagger_locked(const RtSysEvent *ev, LmHeap *dst_heap, V *tagger);
void sys_proc_roots_locked(uint64_t only_pid);
void sys_watch_roots_locked(uint64_t only_pid);
void sys_release_proc_slot_on_sched(int idx, int64_t expected_id);
void sys_proc_cleanup_all(void);
void sys_watch_cleanup_all(void);
void sys_fs_fd_cleanup_all(void);

#endif
