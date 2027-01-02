#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_proc_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

// Synchronous dirty-pool command runner (System.cmd/3 equivalent)
typedef struct SyncCmdJob {
    RtSched *sched;
    pid_t child; // Under sched->wake_mu. Zero before publication, -1 if cancelled or disarmed.
    char **argv;
    char **envp;
    char *cwd;
    uint8_t *in_buf;
    size_t in_len;
    char *out_buf;
    size_t out_len;
    char *err_buf;
    size_t err_len;
    int exit_code;
    int sys_err;
    bool inherit_stdio;
} SyncCmdJob;

// The worker alone reaps the child. Keep its PID reserved until cancellation
// can no longer signal the process group, including after both pipes close.
static void sync_cmd_cancel(void *ud) {
    SyncCmdJob *j = ud;
    if (j->child > 0) {
        if (kill(-j->child, SIGKILL) < 0) (void)kill(j->child, SIGKILL);
    }
    j->child = -1;
}

static void sync_cmd_io_pipes(SyncCmdJob *j, int in_fd, int out_fd, int err_fd) {
    size_t out_cap = 4096, err_cap = 1024;
    size_t in_off = 0;
    j->out_buf = (char *)malloc(out_cap);
    j->err_buf = (char *)malloc(err_cap);
    if (in_fd >= 0) {
        int fl = fcntl(in_fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(in_fd, F_SETFL, fl | O_NONBLOCK);
    }
    while (in_fd >= 0 || out_fd >= 0 || err_fd >= 0) {
        struct pollfd pfds[3];
        int nf = 0, map[3] = {0, 0, 0};
        if (in_fd >= 0) { pfds[nf].fd = in_fd; pfds[nf].events = POLLOUT; pfds[nf].revents = 0; map[nf++] = 2; }
        if (out_fd >= 0) { pfds[nf].fd = out_fd; pfds[nf].events = POLLIN; pfds[nf].revents = 0; map[nf++] = 0; }
        if (err_fd >= 0) { pfds[nf].fd = err_fd; pfds[nf].events = POLLIN; pfds[nf].revents = 0; map[nf++] = 1; }
        int r = poll(pfds, (nfds_t)nf, 200);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) break;
        for (int i = 0; i < nf; i++) {
            if (map[i] == 2) {
                if (!(pfds[i].revents & (POLLOUT | POLLHUP | POLLERR))) continue;
                if (in_off >= j->in_len || (pfds[i].revents & (POLLHUP | POLLERR))) {
                    close(in_fd);
                    in_fd = -1;
                    continue;
                }
                ssize_t w = write(in_fd, j->in_buf + in_off, j->in_len - in_off);
                if (w > 0) {
                    in_off += (size_t)w;
                    if (in_off >= j->in_len) {
                        close(in_fd);
                        in_fd = -1;
                    }
                } else if (w < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    close(in_fd);
                    in_fd = -1;
                }
                continue;
            }
            if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char tmp[16384];
            ssize_t n = read(pfds[i].fd, tmp, sizeof(tmp));
            if (n > 0) {
                if (map[i] == 0 && j->out_len + (size_t)n < 64 * 1024 * 1024) {
                    if (j->out_len + (size_t)n + 1 > out_cap) {
                        while (j->out_len + (size_t)n + 1 > out_cap) out_cap *= 2;
                        j->out_buf = (char *)realloc(j->out_buf, out_cap);
                    }
                    memcpy(j->out_buf + j->out_len, tmp, (size_t)n);
                    j->out_len += (size_t)n;
                } else if (map[i] == 1 && j->err_len + (size_t)n < 4 * 1024 * 1024) {
                    if (j->err_len + (size_t)n + 1 > err_cap) {
                        while (j->err_len + (size_t)n + 1 > err_cap) err_cap *= 2;
                        j->err_buf = (char *)realloc(j->err_buf, err_cap);
                    }
                    memcpy(j->err_buf + j->err_len, tmp, (size_t)n);
                    j->err_len += (size_t)n;
                }
            } else if (n == 0 || errno != EINTR) {
                close(pfds[i].fd);
                if (map[i] == 0) out_fd = -1;
                else err_fd = -1;
            }
        }
    }
    if (in_fd >= 0) close(in_fd);
    if (out_fd >= 0) close(out_fd);
    if (err_fd >= 0) close(err_fd);
}

static void sync_cmd_worker(void *ud) {
    SyncCmdJob *j = (SyncCmdJob *)ud;
    RtSched *s = j->sched;
    if (s) {
        pthread_mutex_lock(&s->wake_mu);
        bool cancelled = j->child < 0;
        pthread_mutex_unlock(&s->wake_mu);
        if (cancelled) return;
    }
    int in_p[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (!j->inherit_stdio) {
        if (j->in_len > 0 && pipe(in_p) != 0) { j->sys_err = errno; return; }
        if (pipe(out_p) != 0) { j->sys_err = errno; if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); } return; }
        if (pipe(err_p) != 0) { j->sys_err = errno; if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); } close(out_p[0]); close(out_p[1]); return; }
    }

    pid_t pid = fork();
    if (pid < 0) {
        j->sys_err = errno;
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        return;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (j->cwd && j->cwd[0] && chdir(j->cwd) != 0) _exit(126);
        if (!j->inherit_stdio) {
            if (in_p[0] >= 0) {
                dup2(in_p[0], STDIN_FILENO);
            } else {
                int devnull = open("/dev/null", O_RDONLY);
                if (devnull >= 0) dup2(devnull, STDIN_FILENO);
            }
            dup2(out_p[1], STDOUT_FILENO);
            dup2(err_p[1], STDERR_FILENO);
        }
        int maxfd = (int)sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 4096) maxfd = 1024;
        for (int fd = 3; fd < maxfd; fd++) close(fd);
        if (j->envp) {
            environ = j->envp;
        }
        execvp(j->argv[0], j->argv);
        _exit(127);
    }
    // Establish the group from both sides of fork before publishing the PID.
    (void)setpgid(pid, pid);
    if (in_p[0] >= 0) close(in_p[0]);
    if (out_p[1] >= 0) close(out_p[1]);
    if (err_p[1] >= 0) close(err_p[1]);
    if (s) {
        pthread_mutex_lock(&s->wake_mu);
        bool cancelled = j->child < 0;
        j->child = pid;
        if (cancelled) sync_cmd_cancel(j);
        pthread_mutex_unlock(&s->wake_mu);
    }
    if (!j->inherit_stdio) sync_cmd_io_pipes(j, in_p[1], out_p[0], err_p[0]);
    if (s) {
        siginfo_t info;
        while (waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT) < 0 && errno == EINTR) {}
        pthread_mutex_lock(&s->wake_mu);
        j->child = -1;
        pthread_mutex_unlock(&s->wake_mu);
    }
    int st = 0;
    pid_t waited;
    do { waited = waitpid(pid, &st, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0) { j->sys_err = errno; return; }
    j->exit_code = sys_decode_wait_status(st);
}

static void sync_cmd_cleanup(void *ud) {
    SyncCmdJob *j = (SyncCmdJob *)ud;
    if (!j) return;
    sys_free_strvec(j->argv);
    sys_free_strvec(j->envp);
    free(j->cwd);
    free(j->in_buf);
    free(j->out_buf);
    free(j->err_buf);
    free(j);
}

V instar_sys_proc_run(int n, V *args) {
    if (n < 3) return rt_err(vs("invalid arguments"));
    if (!sys_proc_args_clean(args[0], args[1], args[2], VUNIT)) return rt_err(vs(RT_ERR_NUL));
    SyncCmdJob *j = (SyncCmdJob *)calloc(1, sizeof(SyncCmdJob));
    j->sched = rt_sched;
    j->argv = sys_build_argv(args[0], args[1], NULL);
    j->cwd = strdup(str(args[2]));
    bool ok = rt_dirty_submit_cancellable(sync_cmd_worker, sync_cmd_cancel, sync_cmd_cleanup, j);
    if (!ok) {
        rt_release();
        return rt_err(vs("dirty pool overloaded"));
    }
    if (j->sys_err != 0) {
        V e = rt_err(vs(strerror(j->sys_err)));
        rt_release();
        return e;
    }
    static const char *keys[3] = { "code", "stdout", "stderr" };
    V vals[3] = {
        vi(j->exit_code),
        rt_text(j->out_buf ? j->out_buf : "", j->out_len),
        rt_text(j->err_buf ? j->err_buf : "", j->err_len),
    };
    rt_release();
    return rt_ok(record("CmdOut", 3, keys, vals, VUNIT));
}

V instar_sys_proc_run_bytes(int n, V *args) {
    if (n < 5) return rt_err(vs("invalid arguments"));
    if (!sys_proc_args_clean(args[0], args[1], args[2], args[3])) return rt_err(vs(RT_ERR_NUL));
    if (args[4].kind != V_BYTES) return rt_err(vs("stdin must be Bytes"));
    size_t ilen = v_bytes_len(args[4]);
    if (ilen > 16 * 1024 * 1024) return rt_err(vs("stdin exceeds 16 MiB"));
    SyncCmdJob *j = (SyncCmdJob *)calloc(1, sizeof(SyncCmdJob));
    j->sched = rt_sched;
    j->argv = sys_build_argv(args[0], args[1], NULL);
    j->envp = size(args[3]) > 0 ? sys_build_envp(args[3]) : NULL;
    j->cwd = strdup(str(args[2]));
    if (ilen > 0) {
        j->in_buf = (uint8_t *)malloc(ilen);
        if (!j->in_buf) { sync_cmd_cleanup(j); return rt_err(vs("out of memory")); }
        memcpy(j->in_buf, v_bytes_ptr(args[4]), ilen);
        j->in_len = ilen;
    }
    bool ok = rt_dirty_submit_cancellable(sync_cmd_worker, sync_cmd_cancel, sync_cmd_cleanup, j);
    if (!ok) {
        rt_release();
        return rt_err(vs("dirty pool overloaded"));
    }
    if (j->sys_err != 0) {
        V e = rt_err(vs(strerror(j->sys_err)));
        rt_release();
        return e;
    }
    static const char *keys[3] = { "code", "stdout", "stderr" };
    V vals[3] = { vi(j->exit_code), VUNIT, VUNIT };
    LmFrame fr = {lm_top, vals, 3};
    lm_top = &fr;
    vals[1] = v_bytes(j->out_buf ? (const uint8_t *)j->out_buf : (const uint8_t *)"", j->out_len);
    vals[2] = rt_text(j->err_buf ? j->err_buf : "", j->err_len);
    rt_release();
    return lm_return(&fr, rt_ok(record("CmdBytesOut", 3, keys, vals, VUNIT)));
}


V instar_sys_proc_status(int n, V *args) {
    if (n < 4) return rt_err(vs("invalid arguments"));
    if (!sys_proc_args_clean(args[0], args[1], args[2], args[3])) return rt_err(vs(RT_ERR_NUL));
    SyncCmdJob *j = calloc(1, sizeof(*j));
    if (!j) return rt_err(vs("out of memory"));
    j->sched = rt_sched;
    j->argv = sys_build_argv(args[0], args[1], NULL);
    j->envp = size(args[3]) > 0 ? sys_build_envp(args[3]) : NULL;
    j->cwd = strdup(str(args[2]));
    j->inherit_stdio = true;
    bool ok = rt_dirty_submit_cancellable(sync_cmd_worker, sync_cmd_cancel, sync_cmd_cleanup, j);
    int error = ok ? j->sys_err : 0;
    int code = ok ? j->exit_code : 0;
    rt_release();
    if (!ok) return rt_err(vs("dirty pool overloaded"));
    if (error) return rt_err(vs(strerror(error)));
    return rt_ok(vi(code));
}
