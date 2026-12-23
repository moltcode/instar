#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_proc_internal.h"
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

typedef struct SysWriteJob {
    SysStdinHandle *in_h;
    uint8_t *data;
    size_t len;
    int err;
} SysWriteJob;

static void sys_write_worker(void *ud) {
    SysWriteJob *j = (SysWriteJob *)ud;
    const uint8_t *ptr = j->data;
    size_t rem = j->len;
    while (rem > 0) {
        ssize_t w = write(j->in_h->fd, ptr, rem);
        if (w < 0) {
            if (errno == EINTR) continue;
            j->err = errno;
            return;
        }
        ptr += w;
        rem -= (size_t)w;
    }
}

static void sys_write_cleanup(void *ud) {
    SysWriteJob *j = (SysWriteJob *)ud;
    if (!j) return;
    sys_stdin_release(j->in_h);
    free(j->data);
    free(j);
}

V instar_sys_proc_write(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid arguments"));
    SysStdinHandle *in_h = NULL;
    pthread_mutex_lock(&g_sys_mu);
    int idx = sys_find_proc_by_id_locked(args[0].i);
    if (idx >= 0 && !g_procs[idx].stopping && g_procs[idx].in_h)
        in_h = sys_stdin_retain_locked(g_procs[idx].in_h);
    pthread_mutex_unlock(&g_sys_mu);
    if (!in_h) return rt_err(vs("process stdin closed"));

    size_t len = v_bytes_len(args[1]);
    if (len == 0) {
        sys_stdin_release(in_h);
        return rt_ok(VUNIT);
    }

    SysWriteJob *j = (SysWriteJob *)calloc(1, sizeof(SysWriteJob));
    j->in_h = in_h;
    j->len = len;
    j->data = (uint8_t *)malloc(len);
    memcpy(j->data, v_bytes_ptr(args[1]), len);

    if (!rt_dirty_submit_owned(sys_write_worker, sys_write_cleanup, j)) return rt_err(vs("dirty pool overloaded"));
    int err = j->err;
    rt_release();
    if (err != 0) return rt_err(vs(strerror(err)));
    return rt_ok(VUNIT);
}

V instar_sys_proc_close_stdin(int n, V *args) {
    if (n < 1) return VUNIT;
    SysStdinHandle *in_h = NULL;
    pthread_mutex_lock(&g_sys_mu);
    int idx = sys_find_proc_by_id_locked(args[0].i);
    if (idx >= 0 && !g_procs[idx].is_pty && g_procs[idx].in_h) {
        in_h = g_procs[idx].in_h;
        g_procs[idx].in_h = NULL;
    }
    pthread_mutex_unlock(&g_sys_mu);
    sys_stdin_release(in_h);
    return VUNIT;
}

V instar_sys_proc_signal(int n, V *args) {
    if (n < 2) return rt_err(vs("invalid arguments"));
    pid_t pid = -1;
    pthread_mutex_lock(&g_sys_mu);
    int idx = sys_find_proc_by_id_locked(args[0].i);
    if (idx >= 0 && !g_procs[idx].reaped) pid = g_procs[idx].os_pid;
    pthread_mutex_unlock(&g_sys_mu);
    if (pid <= 0) return rt_err(vs("process not running"));
    if (kill(-pid, (int)args[1].i) != 0 && kill(pid, (int)args[1].i) != 0)
        return rt_err(vs(strerror(errno)));
    return rt_ok(VUNIT);
}

V instar_sys_proc_kill(int n, V *args) {
    if (n < 1) return VUNIT;
    int64_t hid = args[0].i;
    int idx = -1;
    uint64_t hk = 0;
    uint64_t owner = 0;
    pthread_mutex_lock(&g_sys_mu);
    idx = sys_find_proc_by_id_locked(hid);
    if (idx >= 0) {
        hk = g_procs[idx].hook_id;
        g_procs[idx].hook_id = 0;
        owner = g_procs[idx].owner_pid;
    }
    pthread_mutex_unlock(&g_sys_mu);
    if (idx >= 0) {
        if (hk) {
            rt_remove_exit_hook_pid(owner, hk);
        }
        sys_kill_and_reap_proc(idx, hid);
    }
    return VUNIT;
}

V instar_sys_proc_alive(int n, V *args) {
    if (n < 1) return vb(false);
    pthread_mutex_lock(&g_sys_mu);
    int idx = sys_find_proc_by_id_locked(args[0].i);
    bool alive = (idx >= 0 && !g_procs[idx].reaped);
    pthread_mutex_unlock(&g_sys_mu);
    return vb(alive);
}

bool sys_pty_size(V cols, V rows, struct winsize *ws) {
    if (cols.i > UINT16_MAX || rows.i > UINT16_MAX) return false;
    memset(ws, 0, sizeof(*ws));
    ws->ws_col = (unsigned short)(cols.i > 0 ? cols.i : 80);
    ws->ws_row = (unsigned short)(rows.i > 0 ? rows.i : 24);
    return true;
}

V instar_sys_pty_resize(int n, V *args) {
    if (n < 3) return rt_err(vs("invalid arguments"));
    struct winsize ws;
    if (!sys_pty_size(args[1], args[2], &ws)) return rt_err(vs(SYS_ERR_PTY_SIZE));
    SysStdinHandle *in_h = NULL;
    pthread_mutex_lock(&g_sys_mu);
    int idx = sys_find_proc_by_id_locked(args[0].i);
    if (idx >= 0 && g_procs[idx].is_pty && !g_procs[idx].stopping && g_procs[idx].in_h)
        in_h = sys_stdin_retain_locked(g_procs[idx].in_h);
    pthread_mutex_unlock(&g_sys_mu);
    if (!in_h) return rt_err(vs("PTY closed"));

    int rc = ioctl(in_h->fd, TIOCSWINSZ, &ws);
    int err = errno;
    sys_stdin_release(in_h);
    if (rc != 0) return rt_err(vs(strerror(err)));
    return rt_ok(VUNIT);
}

V instar_sys_pty_close(int n, V *args) {
    return instar_sys_proc_kill(n, args);
}
