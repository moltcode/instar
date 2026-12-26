#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_internal.h"
#include "rt_sys_fs_internal.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/event.h>
#elif defined(__linux__)
#include <poll.h>
#include <sys/inotify.h>
#endif

// ---------------------------------------------------------------------------
// Filesystem Watcher (native notifications + snapshot diff, auto-stopped on exit)
// ---------------------------------------------------------------------------

// Up to 64 watchers, each with two snapshots of 256 entries. At 272 bytes
// per entry, the snapshots use up to 8.5 MiB in total.

#define RT_SYS_MAX_WATCHES     64

typedef struct FsStamp {
    char name[256];
    int64_t mtime_ns;
    int64_t size;
} FsStamp;

#if defined(__linux__)
typedef struct LinuxWatch {
    int fd;
    int stop_pipe[2];
    int root_wd;
    int parent_wd;
    size_t name_offset;
    size_t name_len;
} LinuxWatch;

static const uint32_t sys_watch_mask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE |
    IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;

static void sys_watch_linux_close(LinuxWatch *watch) {
    if (watch->fd >= 0) close(watch->fd);
    if (watch->stop_pipe[0] >= 0) close(watch->stop_pipe[0]);
    if (watch->stop_pipe[1] >= 0) close(watch->stop_pipe[1]);
    watch->fd = watch->stop_pipe[0] = watch->stop_pipe[1] = -1;
}

static int sys_watch_linux_open(LinuxWatch *watch, const char *path, bool is_dir) {
    watch->fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (watch->fd < 0) return errno;

    // The parent tracks the name across renames. The root watch also catches
    // writes through a different name for the same inode and edits in a directory.
    size_t end = strlen(path);
    while (end > 0 && path[end - 1] == '/') end--;
    size_t start = end;
    while (start > 0 && path[start - 1] != '/') start--;
    watch->name_offset = start;
    watch->name_len = end - start;
    watch->parent_wd = -1;
    if (end > 0) {
        char parent[PATH_MAX];
        if (start == 0) {
            strcpy(parent, ".");
        } else {
            memcpy(parent, path, start);
            parent[start] = '\0';
        }
        watch->parent_wd = inotify_add_watch(watch->fd, parent, sys_watch_mask);
    }
    watch->root_wd = inotify_add_watch(watch->fd, path, sys_watch_mask);
    if ((watch->root_wd >= 0 || (!is_dir && watch->parent_wd >= 0)) &&
        pipe2(watch->stop_pipe, O_CLOEXEC | O_NONBLOCK) == 0) return 0;

    int err = errno;
    sys_watch_linux_close(watch);
    return err;
}

static int sys_watch_linux_drain(LinuxWatch *watch, const char *path) {
    bool changed = false;
    bool reattach = false;
    // Bound each drain so a busy directory can't keep the thread from checking
    // the stop pipe or taking the next snapshot. Excess events stay readable.
    char buffer[8192];
    for (int batch = 0; batch < 4; batch++) {
        ssize_t len = read(watch->fd, buffer, sizeof(buffer));
        if (len < 0 && errno == EINTR) continue;
        if (len < 0 && errno == EAGAIN) break;
        if (len <= 0) return -1;

        for (size_t offset = 0; offset < (size_t)len;) {
            struct inotify_event ev;
            memcpy(&ev, buffer + offset, sizeof(ev));
            const char *name = buffer + offset + sizeof(ev);
            offset += sizeof(ev) + ev.len;

            if (ev.mask & IN_Q_OVERFLOW) {
                changed = reattach = true;
                continue;
            }
            if (ev.wd == watch->root_wd) {
                changed = true;
                if (ev.mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) reattach = true;
                if (ev.mask & IN_IGNORED) watch->root_wd = -1;
            }
            if (ev.wd == watch->parent_wd) {
                if (ev.len == 0 || (strlen(name) == watch->name_len &&
                    memcmp(name, path + watch->name_offset, watch->name_len) == 0)) {
                    changed = true;
                    if (ev.mask & (IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                   IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) reattach = true;
                }
                if (ev.mask & IN_IGNORED) watch->parent_wd = -1;
            }
        }
    }

    if (reattach) {
        int wd = inotify_add_watch(watch->fd, path, sys_watch_mask);
        if (watch->root_wd >= 0 && watch->root_wd != watch->parent_wd && watch->root_wd != wd)
            (void)inotify_rm_watch(watch->fd, watch->root_wd);
        watch->root_wd = wd;
    }
    return changed;
}

static bool sys_watch_linux_wait(LinuxWatch *watch, const char *path) {
    struct pollfd fds[] = {
        { .fd = watch->fd, .events = POLLIN },
        { .fd = watch->stop_pipe[0], .events = POLLIN },
    };
    for (;;) {
        int ready = poll(fds, 2, -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || fds[1].revents || !(fds[0].revents & POLLIN)) return false;
        int changed = sys_watch_linux_drain(watch, path);
        if (changed != 0) return changed > 0;
    }
}
#endif

typedef struct RtSysWatch {
    bool active;
    bool stopping;
    int64_t id;
    char *root_path;
    FsStamp *init_stamps;
    int init_stamp_count;
#ifdef __APPLE__
    int kq_fd;
    int watch_fd;
#elif defined(__linux__)
    LinuxWatch linux_watch;
#endif
    uint64_t owner_pid;
    LmHeap *tagger_heap;
    V tagger;
    uint64_t hook_id;
    pthread_t thread;
    bool thread_started;
} RtSysWatch;

static RtSysWatch g_watches[RT_SYS_MAX_WATCHES];

static int sys_scan_dir_stamps(const char *root, FsStamp *out, int cap) {
    struct stat st;
    if (stat(root, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) {
        snprintf(out[0].name, sizeof(out[0].name), ".");
        out[0].mtime_ns = sys_stat_mtime_ns(&st);
        out[0].size = (int64_t)st.st_size;
        return 1;
    }
    DIR *d = opendir(root);
    if (!d) return 0;
    int cnt = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && cnt < cap) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", root, de->d_name);
        if (lstat(full, &st) == 0) {
            snprintf(out[cnt].name, sizeof(out[cnt].name), "%s", de->d_name);
            out[cnt].mtime_ns = sys_stat_mtime_ns(&st);
            out[cnt].size = (int64_t)st.st_size;
            cnt++;
        }
    }
    closedir(d);
    return cnt;
}

static const FsStamp *sys_find_stamp(const FsStamp *arr, int n, const char *name) {
    for (int i = 0; i < n; i++) {
        if (strcmp(arr[i].name, name) == 0) return &arr[i];
    }
    return NULL;
}

static void sys_emit_watch_event(int idx, int64_t hid, uint64_t owner, const char *root,
                                 const char *entry_name, const char *kind) {
    RtSysEvent *ev = (RtSysEvent *)calloc(1, sizeof(RtSysEvent));
    ev->kind = SYS_EV_FS_CHANGED;
    ev->slot_idx = idx;
    ev->handle_id = hid;
    ev->target_pid = owner;
    ev->change_kind = kind;
    if (strcmp(entry_name, ".") == 0) {
        ev->path = strdup(root);
    } else {
        size_t rl = strlen(root), nl = strlen(entry_name);
        ev->path = (char *)malloc(rl + nl + 2);
        snprintf(ev->path, rl + nl + 2, "%s/%s", root, entry_name);
    }
    sys_post_event(ev);
}

static void *sys_watch_main(void *arg) {
    int idx = (int)(intptr_t)arg;
    enum { MAX_STAMPS = 256 };
    FsStamp *curr = (FsStamp *)calloc(MAX_STAMPS, sizeof(FsStamp));

    pthread_mutex_lock(&g_sys_mu);
    char *root = strdup(g_watches[idx].root_path);
    int64_t hid = g_watches[idx].id;
    uint64_t owner = g_watches[idx].owner_pid;
    FsStamp *prev = g_watches[idx].init_stamps;
    g_watches[idx].init_stamps = NULL;
    int prev_n = g_watches[idx].init_stamp_count;
#ifdef __APPLE__
    int kq = g_watches[idx].kq_fd;
    g_watches[idx].kq_fd = -1;
    int wfd = g_watches[idx].watch_fd;
    g_watches[idx].watch_fd = -1;
#elif defined(__linux__)
    LinuxWatch linux_watch = g_watches[idx].linux_watch;
#endif
    pthread_mutex_unlock(&g_sys_mu);

    for (;;) {
        pthread_mutex_lock(&g_sys_mu);
        bool stopping = g_watches[idx].stopping;
        pthread_mutex_unlock(&g_sys_mu);
        if (stopping) break;

#ifdef __APPLE__
        if (kq >= 0) {
            struct kevent out_ev;
            struct timespec ts = { 0, 40 * 1000 * 1000 }; // 40ms responsive wakeup
            (void)kevent(kq, NULL, 0, &out_ev, 1, &ts);
        } else {
            usleep(40000);
        }
#elif defined(__linux__)
        if (!sys_watch_linux_wait(&linux_watch, root)) break;
#else
        usleep(40000);
#endif

        pthread_mutex_lock(&g_sys_mu);
        stopping = g_watches[idx].stopping;
        pthread_mutex_unlock(&g_sys_mu);
        if (stopping) break;

        int curr_n = sys_scan_dir_stamps(root, curr, MAX_STAMPS);
        for (int i = 0; i < curr_n; i++) {
            const FsStamp *old = sys_find_stamp(prev, prev_n, curr[i].name);
            if (!old) {
                sys_emit_watch_event(idx, hid, owner, root, curr[i].name, "created");
            } else if (old->mtime_ns != curr[i].mtime_ns || old->size != curr[i].size) {
                sys_emit_watch_event(idx, hid, owner, root, curr[i].name, "modified");
            }
        }
        for (int i = 0; i < prev_n; i++) {
            if (!sys_find_stamp(curr, curr_n, prev[i].name)) {
                sys_emit_watch_event(idx, hid, owner, root, prev[i].name, "removed");
            }
        }
        memcpy(prev, curr, (size_t)curr_n * sizeof(FsStamp));
        prev_n = curr_n;
    }

#ifdef __APPLE__
    if (wfd >= 0) close(wfd);
    if (kq >= 0) close(kq);
#elif defined(__linux__)
    pthread_mutex_lock(&g_sys_mu);
    sys_watch_linux_close(&g_watches[idx].linux_watch);
    pthread_mutex_unlock(&g_sys_mu);
#endif
    free(root);
    free(prev);
    free(curr);
    return NULL;
}

static void sys_stop_watch_slot(int idx, int64_t expected_id) {
    pthread_t th = 0;
    bool join_th = false;
    char *rp = NULL;
    LmHeap *th_heap = NULL;

    pthread_mutex_lock(&g_sys_mu);
    RtSysWatch *w = &g_watches[idx];
    // Explicit stop and the owner's exit hook can race. The first stopper
    // owns the join and keeps the slot live until the thread has exited.
    if (!w->active || w->stopping || (expected_id != 0 && w->id != expected_id)) {
        pthread_mutex_unlock(&g_sys_mu);
        return;
    }
    w->stopping = true;
#if defined(__linux__)
    if (w->linux_watch.stop_pipe[1] >= 0) rt_notify_pipe(w->linux_watch.stop_pipe[1]);
#endif
    th = w->thread;
    join_th = w->thread_started;
    w->thread_started = false;
    w->hook_id = 0;
    th_heap = w->tagger_heap;
    w->tagger_heap = NULL;
    w->tagger = VUNIT;
    pthread_mutex_unlock(&g_sys_mu);

    if (th_heap) lm_heap_destroy(th_heap);
    if (join_th) pthread_join(th, NULL);

    pthread_mutex_lock(&g_sys_mu);
    rp = g_watches[idx].root_path;
    g_watches[idx].root_path = NULL;
    FsStamp *init_s = g_watches[idx].init_stamps;
    g_watches[idx].init_stamps = NULL;
#ifdef __APPLE__
    int kq = g_watches[idx].kq_fd;
    g_watches[idx].kq_fd = -1;
    int wfd = g_watches[idx].watch_fd;
    g_watches[idx].watch_fd = -1;
#elif defined(__linux__)
    sys_watch_linux_close(&g_watches[idx].linux_watch);
#endif
    g_watches[idx].active = false;
    if (g_active_sources > 0) g_active_sources--;
    pthread_mutex_unlock(&g_sys_mu);
#ifdef __APPLE__
    if (wfd >= 0) close(wfd);
    if (kq >= 0) close(kq);
#endif
    free(init_s);
    free(rp);
}

static void sys_watch_owner_exit_hook(void *ud, V exiting_pid, V reason) {
    (void)exiting_pid;
    (void)reason;
    int64_t hid = (int64_t)(intptr_t)ud;
    int idx = -1;
    pthread_mutex_lock(&g_sys_mu);
    for (int i = 0; i < RT_SYS_MAX_WATCHES; i++) {
        if (g_watches[i].active && g_watches[i].id == hid) { idx = i; break; }
    }
    pthread_mutex_unlock(&g_sys_mu);
    if (idx >= 0) sys_stop_watch_slot(idx, hid);
}

V instar_sys_watch_stop(int n, V *args);
static void sys_watch_unwanted(void *hid) {
    V id = vi((int64_t)(intptr_t)hid);
    (void)instar_sys_watch_stop(1, &id);
}

V instar_sys_watch_start(int n, V *args) {
    if (n < 3 || !rt_sched) return rt_err(vs("invalid fs_watch::start arguments"));
    if (!rt_c_string(args[0])) return rt_err(vs(RT_ERR_NUL));
    const char *path = str(args[0]);
    struct stat st;
    if (stat(path, &st) != 0) return rt_err(vs(strerror(errno)));

    uint64_t owner_packed;
    if (!sys_live_owner(args[2], &owner_packed)) return rt_err(vs(SYS_ERR_OWNER));

#if defined(__linux__)
    // Subscribe before taking the baseline so a change between the scan and
    // starting the thread leaves an event pending.
    LinuxWatch linux_watch = { .stop_pipe = { -1, -1 } };
    int err = sys_watch_linux_open(&linux_watch, path, S_ISDIR(st.st_mode));
    if (err != 0) return rt_err(vs(strerror(err)));
#endif
    enum { MAX_STAMPS = 256 };
    FsStamp *init_stamps = (FsStamp *)calloc(MAX_STAMPS, sizeof(FsStamp));
    int init_n = sys_scan_dir_stamps(path, init_stamps, MAX_STAMPS);
#ifdef __APPLE__
    int kq = kqueue();
    int wfd = open(path, O_EVTONLY | O_CLOEXEC);
    if (kq >= 0 && wfd >= 0) {
        struct kevent kev;
        EV_SET(&kev, wfd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
               NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME | NOTE_ATTRIB, 0, NULL);
        (void)kevent(kq, &kev, 1, NULL, 0, NULL);
    }
#endif

    LmHeap *th = lm_heap_new(LM_ALLOC_HEAP, 0);
    V saved_watch_tagger = lm_copy_to_heap(th, args[1]);

    int slot = -1;
    pthread_mutex_lock(&g_sys_mu);
    for (int i = 0; i < RT_SYS_MAX_WATCHES; i++) {
        if (!g_watches[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_sys_mu);
        lm_heap_destroy(th);
#ifdef __APPLE__
        if (wfd >= 0) close(wfd);
        if (kq >= 0) close(kq);
#elif defined(__linux__)
        sys_watch_linux_close(&linux_watch);
#endif
        free(init_stamps);
        return rt_err(vs("watcher table full (max 64)"));
    }
    memset(&g_watches[slot], 0, sizeof(RtSysWatch));
    g_watches[slot].active = true;
    int64_t hid = g_next_sys_id++;
    g_watches[slot].id = hid;
    g_watches[slot].root_path = strdup(path);
    g_watches[slot].init_stamps = init_stamps;
    g_watches[slot].init_stamp_count = init_n;
#ifdef __APPLE__
    g_watches[slot].kq_fd = kq;
    g_watches[slot].watch_fd = wfd;
#elif defined(__linux__)
    g_watches[slot].linux_watch = linux_watch;
#endif
    g_watches[slot].owner_pid = owner_packed;
    g_watches[slot].tagger_heap = th;
    g_watches[slot].tagger = saved_watch_tagger;
    g_active_sources++;

    int rc = pthread_create(&g_watches[slot].thread, NULL, sys_watch_main, (void *)(intptr_t)slot);
    g_watches[slot].thread_started = (rc == 0);
    pthread_mutex_unlock(&g_sys_mu);

    if (rc == 0) {
        uint64_t hk = rt_add_exit_hook_pid(owner_packed, sys_watch_owner_exit_hook, (void *)(intptr_t)hid);
        if (hk != 0) {
            bool keep_hook = false;
            pthread_mutex_lock(&g_sys_mu);
            if (g_watches[slot].active && g_watches[slot].id == hid && !g_watches[slot].stopping) {
                g_watches[slot].hook_id = hk;
                keep_hook = true;
            }
            pthread_mutex_unlock(&g_sys_mu);
            if (!keep_hook)
                rt_remove_exit_hook_pid(owner_packed, hk);
        }
    }

    if (rc != 0) {
        sys_stop_watch_slot(slot, hid);
        return rt_err(vs("failed to start watcher thread"));
    }

    rt_hold(sys_watch_unwanted, (void *)(intptr_t)hid);
    static const char *keys[2] = { "id", "path" };
    V vals[2] = { vi(hid), args[0] };
    V res = rt_ok(record("FsWatch", 2, keys, vals, VUNIT));
    rt_keep();
    return res;
}

V instar_sys_watch_stop(int n, V *args) {
    if (n < 1) return VUNIT;
    int slot = -1;
    uint64_t hk = 0;
    uint64_t owner = 0;
    pthread_mutex_lock(&g_sys_mu);
    for (int i = 0; i < RT_SYS_MAX_WATCHES; i++) {
        if (g_watches[i].active && g_watches[i].id == args[0].i) {
            slot = i;
            hk = g_watches[i].hook_id;
            g_watches[i].hook_id = 0;
            owner = g_watches[i].owner_pid;
            break;
        }
    }
    pthread_mutex_unlock(&g_sys_mu);
    if (slot >= 0) {
        if (hk) {
            rt_remove_exit_hook_pid(owner, hk);
        }
        sys_stop_watch_slot(slot, args[0].i);
    }
    return VUNIT;
}

void sys_watch_roots_locked(uint64_t only_pid) {
    (void)only_pid;
}

bool sys_watch_event_tagger_locked(const RtSysEvent *ev, LmHeap *dst_heap, V *tagger) {
    int idx = ev->slot_idx;
    if (idx < 0 || idx >= RT_SYS_MAX_WATCHES || !g_watches[idx].active ||
        g_watches[idx].stopping || g_watches[idx].id != ev->handle_id) return false;
    if (dst_heap && g_watches[idx].tagger.kind != V_UNIT) {
        *tagger = lm_copy_to_heap(dst_heap, g_watches[idx].tagger);
    } else {
        *tagger = VUNIT;
    }
    return true;
}

void sys_watch_cleanup_all(void) {
    for (int i = 0; i < RT_SYS_MAX_WATCHES; i++) {
        sys_stop_watch_slot(i, 0);
    }
}
