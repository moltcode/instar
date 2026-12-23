#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_sys_proc_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif

extern char **environ;

bool sys_proc_args_clean(V exe, V args_list, V cwd, V env) {
    bool ok = rt_c_string(exe) && (cwd.kind != V_STRING || rt_c_string(cwd));
    for (int i = 0; ok && i < v_list_len(args_list); i++) ok = rt_c_string(v_list_at(args_list, i));
    for (int i = 0; ok && i < size(env); i++) ok = rt_c_string(at(env, i));
    return ok;
}

char **sys_build_argv(V exe, V args_list, int *out_argc) {
    int alen = v_list_len(args_list);
    char **argv = (char **)calloc((size_t)(alen + 2), sizeof(char *));
    argv[0] = strdup(str(exe));
    for (int i = 0; i < alen; i++) {
        argv[i + 1] = strdup(str(v_list_at(args_list, i)));
    }
    argv[alen + 1] = NULL;
    if (out_argc) *out_argc = alen + 1;
    return argv;
}

char **sys_build_envp(V env) {
    V pairs = env.kind == V_MAP ? lm_map_pairs(env) : env;
    int base_n = 0;
    if (environ) {
        while (environ[base_n]) base_n++;
    }
    int extra_pairs = size(pairs) / 2;
    char **envp = (char **)calloc((size_t)(base_n + extra_pairs + 1), sizeof(char *));
    int k = 0;
    for (int i = 0; i < base_n; i++) {
        envp[k++] = strdup(environ[i]);
    }
    for (int i = 0; i < extra_pairs * 2; i += 2) {
        const char *ek = str(at(pairs, i));
        const char *ev = str(at(pairs, i + 1));
        size_t kl = strlen(ek), vl = strlen(ev);
        char *pair = (char *)malloc(kl + vl + 2);
        memcpy(pair, ek, kl);
        pair[kl] = '=';
        memcpy(pair + kl + 1, ev, vl + 1);
        bool replaced = false;
        for (int j = 0; j < base_n; j++) {
            if (strncmp(envp[j], ek, kl) == 0 && envp[j][kl] == '=') {
                free(envp[j]);
                envp[j] = pair;
                replaced = true;
                break;
            }
        }
        if (!replaced) envp[k++] = pair;
    }
    envp[k] = NULL;
    return envp;
}

void sys_free_strvec(char **vec) {
    if (!vec) return;
    for (int i = 0; vec[i]; i++) free(vec[i]);
    free(vec);
}

static void sys_proc_unwanted(void *hid) {
    V id = vi((int64_t)(intptr_t)hid);
    (void)instar_sys_proc_kill(1, &id);
}

// The started process or terminal as a record. If the record doesn't fit, the process is killed,
// because the program has no way to stop it.
static V sys_proc_started(const char *type, int64_t hid, pid_t pid) {
    rt_hold(sys_proc_unwanted, (void *)(intptr_t)hid);
    static const char *keys[2] = { "id", "os_pid" };
    V vals[2] = { vi(hid), vi((int64_t)pid) };
    V res = rt_ok(record(type, 2, keys, vals, VUNIT));
    rt_keep();
    return res;
}

V instar_sys_proc_spawn(int n, V *args) {
    if (n < 6 || !rt_sched) return rt_err(vs("invalid process::spawn arguments"));
    V env = args[3].kind == V_MAP ? lm_map_pairs(args[3]) : VUNIT; // before anything is open
    if (!sys_proc_args_clean(args[0], args[1], args[2], env)) return rt_err(vs(RT_ERR_NUL));
    uint64_t owner_packed;
    if (!sys_live_owner(args[5], &owner_packed)) return rt_err(vs(SYS_ERR_OWNER));

    int slot = -1;
    pthread_mutex_lock(&g_sys_mu);
    for (int i = 0; i < RT_SYS_MAX_PROCS; i++) {
        if (!g_procs[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_sys_mu);
        return rt_err(vs("process table full (max 128)"));
    }
    memset(&g_procs[slot], 0, sizeof(RtSysProc));
    g_procs[slot].active = true;
    g_procs[slot].stdout_fd = g_procs[slot].stderr_fd = -1;
    int64_t hid = g_next_sys_id++;
    g_procs[slot].id = hid;
    pthread_mutex_unlock(&g_sys_mu);

    int in_p[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (pipe(in_p) != 0 || pipe(out_p) != 0 || pipe(err_p) != 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
        pthread_mutex_lock(&g_sys_mu);
        g_procs[slot].active = false;
        pthread_mutex_unlock(&g_sys_mu);
        return rt_err(vs(strerror(errno)));
    }
    fcntl(in_p[1], F_SETFD, FD_CLOEXEC);
    fcntl(out_p[0], F_SETFD, FD_CLOEXEC);
    fcntl(err_p[0], F_SETFD, FD_CLOEXEC);

    char **argv = sys_build_argv(args[0], args[1], NULL);
    char **envp = sys_build_envp(env);
    const char *cwd = str(args[2]);

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        sys_free_strvec(argv);
        sys_free_strvec(envp);
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        close(err_p[0]); close(err_p[1]);
        pthread_mutex_lock(&g_sys_mu);
        g_procs[slot].active = false;
        pthread_mutex_unlock(&g_sys_mu);
        return rt_err(vs(strerror(err)));
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (cwd && cwd[0] != '\0' && chdir(cwd) != 0) _exit(126);
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        dup2(err_p[1], STDERR_FILENO);
        int maxfd = (int)sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 4096) maxfd = 1024;
        for (int fd = 3; fd < maxfd; fd++) close(fd);
        execve(argv[0], argv, envp);
        if (!strchr(argv[0], '/')) {
            environ = envp;
            execvp(argv[0], argv);
        }
        _exit(127);
    }

    (void)setpgid(pid, pid);
    sys_free_strvec(argv);
    sys_free_strvec(envp);
    close(in_p[0]);
    close(out_p[1]);
    close(err_p[1]);

    SysStdinHandle *in_h = sys_stdin_new(in_p[1]);

    LmHeap *th = lm_heap_new(LM_ALLOC_HEAP, 0);
    V saved_tagger = lm_copy_to_heap(th, args[4]);
    pthread_mutex_lock(&g_sys_mu);
    g_procs[slot].is_pty = false;
    g_procs[slot].os_pid = pid;
    g_procs[slot].in_h = in_h;
    g_procs[slot].stdout_fd = out_p[0];
    g_procs[slot].stderr_fd = err_p[0];
    g_procs[slot].owner_pid = owner_packed;
    g_procs[slot].tagger_heap = th;
    g_procs[slot].tagger = saved_tagger;
    g_active_sources++;
    int rc = pthread_create(&g_procs[slot].thread, NULL, sys_proc_reader_main, (void *)(intptr_t)slot);
    g_procs[slot].thread_started = (rc == 0);
    pthread_mutex_unlock(&g_sys_mu);

    if (rc == 0) {
        uint64_t hk = rt_add_exit_hook_pid(owner_packed, sys_proc_owner_exit_hook, (void *)(intptr_t)hid);
        if (hk != 0) {
            bool keep_hook = false;
            pthread_mutex_lock(&g_sys_mu);
            if (g_procs[slot].active && g_procs[slot].id == hid &&
                !g_procs[slot].stopping && !g_procs[slot].releasing) {
                g_procs[slot].hook_id = hk;
                keep_hook = true;
            }
            pthread_mutex_unlock(&g_sys_mu);
            if (!keep_hook)
                rt_remove_exit_hook_pid(owner_packed, hk);
        }
    }

    if (rc != 0) {
        sys_kill_and_reap_proc(slot, hid);
        return rt_err(vs("failed to spawn reader thread"));
    }

    return sys_proc_started("Proc", hid, pid);
}

// ---------------------------------------------------------------------------
// Interactive PTY Terminals (openpty + fork, TIOCSWINSZ resize, auto-reap)
// ---------------------------------------------------------------------------
V instar_sys_pty_open(int n, V *args) {
    if (n < 8 || !rt_sched) return rt_err(vs("invalid pty::open arguments"));
    V env = args[3].kind == V_MAP ? lm_map_pairs(args[3]) : VUNIT; // before anything is open
    if (!sys_proc_args_clean(args[0], args[1], args[2], env)) return rt_err(vs(RT_ERR_NUL));
    struct winsize ws;
    if (!sys_pty_size(args[4], args[5], &ws)) return rt_err(vs(SYS_ERR_PTY_SIZE));
    uint64_t owner_packed;
    if (!sys_live_owner(args[7], &owner_packed)) return rt_err(vs(SYS_ERR_OWNER));

    int slot = -1;
    pthread_mutex_lock(&g_sys_mu);
    for (int i = 0; i < RT_SYS_MAX_PROCS; i++) {
        if (!g_procs[i].active) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_sys_mu);
        return rt_err(vs("PTY/process table full (max 128)"));
    }
    memset(&g_procs[slot], 0, sizeof(RtSysProc));
    g_procs[slot].active = true;
    g_procs[slot].stdout_fd = g_procs[slot].stderr_fd = -1;
    int64_t hid = g_next_sys_id++;
    g_procs[slot].id = hid;
    pthread_mutex_unlock(&g_sys_mu);

    int master_fd = -1, slave_fd = -1;
    if (openpty(&master_fd, &slave_fd, NULL, NULL, &ws) != 0) {
        pthread_mutex_lock(&g_sys_mu);
        g_procs[slot].active = false;
        pthread_mutex_unlock(&g_sys_mu);
        return rt_err(vs(strerror(errno)));
    }
    fcntl(master_fd, F_SETFD, FD_CLOEXEC);

    char **argv = sys_build_argv(args[0], args[1], NULL);
    char **envp = sys_build_envp(env);
    const char *cwd = str(args[2]);

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        sys_free_strvec(argv);
        sys_free_strvec(envp);
        close(master_fd);
        close(slave_fd);
        pthread_mutex_lock(&g_sys_mu);
        g_procs[slot].active = false;
        pthread_mutex_unlock(&g_sys_mu);
        return rt_err(vs(strerror(err)));
    }
    if (pid == 0) {
        setsid();
#ifdef TIOCSCTTY
        (void)ioctl(slave_fd, TIOCSCTTY, 0);
#endif
        if (cwd && cwd[0] != '\0' && chdir(cwd) != 0) _exit(126);
        dup2(slave_fd, STDIN_FILENO);
        dup2(slave_fd, STDOUT_FILENO);
        dup2(slave_fd, STDERR_FILENO);
        int maxfd = (int)sysconf(_SC_OPEN_MAX);
        if (maxfd < 0 || maxfd > 4096) maxfd = 1024;
        for (int fd = 3; fd < maxfd; fd++) close(fd);
        execve(argv[0], argv, envp);
        if (!strchr(argv[0], '/')) {
            environ = envp;
            execvp(argv[0], argv);
        }
        _exit(127);
    }

    sys_free_strvec(argv);
    sys_free_strvec(envp);
    close(slave_fd);

    SysStdinHandle *in_h = sys_stdin_new(master_fd);

    LmHeap *th = lm_heap_new(LM_ALLOC_HEAP, 0);
    V saved_pty_tagger = lm_copy_to_heap(th, args[6]);
    pthread_mutex_lock(&g_sys_mu);
    g_procs[slot].is_pty = true;
    g_procs[slot].os_pid = pid;
    g_procs[slot].in_h = in_h;
    g_procs[slot].owner_pid = owner_packed;
    g_procs[slot].tagger_heap = th;
    g_procs[slot].tagger = saved_pty_tagger;
    g_active_sources++;
    int rc = pthread_create(&g_procs[slot].thread, NULL, sys_proc_reader_main, (void *)(intptr_t)slot);
    g_procs[slot].thread_started = (rc == 0);
    pthread_mutex_unlock(&g_sys_mu);

    if (rc == 0) {
        uint64_t hk = rt_add_exit_hook_pid(owner_packed, sys_proc_owner_exit_hook, (void *)(intptr_t)hid);
        if (hk != 0) {
            bool keep_hook = false;
            pthread_mutex_lock(&g_sys_mu);
            if (g_procs[slot].active && g_procs[slot].id == hid &&
                !g_procs[slot].stopping && !g_procs[slot].releasing) {
                g_procs[slot].hook_id = hk;
                keep_hook = true;
            }
            pthread_mutex_unlock(&g_sys_mu);
            if (!keep_hook)
                rt_remove_exit_hook_pid(owner_packed, hk);
        }
    }

    if (rc != 0) {
        sys_kill_and_reap_proc(slot, hid);
        return rt_err(vs("failed to spawn PTY reader thread"));
    }

    return sys_proc_started("Pty", hid, pid);
}

V instar_sys_pty_write(int n, V *args) {
    return instar_sys_proc_write(n, args);
}
