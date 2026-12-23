#ifndef INSTAR_RT_SYS_PROC_INTERNAL_H
#define INSTAR_RT_SYS_PROC_INTERNAL_H

#include "rt_sys_internal.h"
#include <sys/types.h>

#define RT_SYS_MAX_PROCS       128

typedef struct SysStdinHandle {
    int fd;
    int refs; // guarded by g_sys_mu; closed & freed only when refs hits 0
} SysStdinHandle;

typedef struct RtSysProc {
    bool active;
    bool is_pty;
    bool reaped;
    bool stopping;
    bool releasing;
    int64_t id;
    pid_t os_pid;
    SysStdinHandle *in_h; // stdin write pipe or PTY master_fd (refcounted)
    int stdout_fd;        // -1 for PTY; closed only after reader thread exits
    int stderr_fd;        // -1 for PTY; closed only after reader thread exits
    uint64_t owner_pid;
    LmHeap *tagger_heap;
    V tagger;             // isolated inside tagger_heap
    uint64_t hook_id;
    pthread_t thread;
    bool thread_started;
} RtSysProc;

extern RtSysProc g_procs[RT_SYS_MAX_PROCS];

int sys_decode_wait_status(int status);
int sys_find_proc_by_id_locked(int64_t id);
void sys_kill_and_reap_proc(int idx, int64_t expected_id);
void sys_proc_owner_exit_hook(void *ud, V exiting_pid, V reason);
void *sys_proc_reader_main(void *arg);

SysStdinHandle *sys_stdin_new(int fd);
SysStdinHandle *sys_stdin_retain_locked(SysStdinHandle *h);
void sys_stdin_release(SysStdinHandle *h);

// False when an argument, path or variable would be cut short by an embedded NUL.
bool sys_proc_args_clean(V exe, V args_list, V cwd, V env);
#define SYS_ERR_PTY_SIZE "PTY columns and rows go up to 65535"
struct winsize;
// Zero or less means 80 columns or 24 rows. False when the kernel's 16 bits can't hold a size.
bool sys_pty_size(V cols, V rows, struct winsize *ws);
char **sys_build_argv(V exe, V args_list, int *out_argc);
char **sys_build_envp(V env);
void sys_free_strvec(char **vec);

V instar_sys_proc_write(int n, V *args);
V instar_sys_proc_kill(int n, V *args);

#endif
