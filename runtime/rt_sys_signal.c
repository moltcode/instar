#define _DARWIN_C_SOURCE
#define _GNU_SOURCE

#include "rt_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// OS Signal Handling (std::signal) via async-signal-safe self-pipe
// ---------------------------------------------------------------------------

static pthread_mutex_t g_sig_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sig_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_sig_shutdown = 0;
static bool g_sig_installed = false;

static void sig_shutdown_handler(int signo) {
    (void)signo;
    g_sig_shutdown = 1;
    int wfd = g_sig_pipe[1];
    if (wfd >= 0) {
        char b = 1;
        ssize_t ignored = write(wfd, &b, 1);
        (void)ignored;
    }
}

V instar_signal_trap_shutdown(int n, V *args) {
    (void)n; (void)args;
    pthread_mutex_lock(&g_sig_mu);
    if (!g_sig_installed) {
        if (pipe(g_sig_pipe) != 0) {
            int e = errno;
            pthread_mutex_unlock(&g_sig_mu);
            return rt_err(vs(strerror(e)));
        }
        (void)fcntl(g_sig_pipe[0], F_SETFL, O_NONBLOCK);
        (void)fcntl(g_sig_pipe[1], F_SETFL, O_NONBLOCK);
        (void)fcntl(g_sig_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(g_sig_pipe[1], F_SETFD, FD_CLOEXEC);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = sig_shutdown_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        if (sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
            int e = errno;
            close(g_sig_pipe[0]);
            close(g_sig_pipe[1]);
            g_sig_pipe[0] = g_sig_pipe[1] = -1;
            pthread_mutex_unlock(&g_sig_mu);
            return rt_err(vs(strerror(e)));
        }
        g_sig_installed = true;
    }
    pthread_mutex_unlock(&g_sig_mu);
    return rt_ok(VUNIT);
}

V instar_signal_shutdown_requested(int n, V *args) {
    (void)n; (void)args;
    return vb(g_sig_shutdown != 0);
}

typedef struct SigWaitJob {
    int fd;
    int timeout_ms;
    bool triggered;
} SigWaitJob;

static void sig_wait_cleanup(void *ud) { free(ud); }

static void sig_wait_worker(void *ud) {
    SigWaitJob *j = (SigWaitJob *)ud;
    if (g_sig_shutdown != 0) {
        j->triggered = true;
        return;
    }
    if (j->fd < 0) return;
    struct pollfd pfd = {.fd = j->fd, .events = POLLIN, .revents = 0};
    int pr = poll(&pfd, 1, j->timeout_ms);
    if (pr > 0 || g_sig_shutdown != 0) {
        j->triggered = true;
    }
}

V instar_signal_wait_shutdown(int n, V *args) {
    if (n < 1 || args[0].kind != V_INT) return vb(false);
    if (g_sig_shutdown != 0) return vb(true);
    pthread_mutex_lock(&g_sig_mu);
    int rfd = g_sig_pipe[0];
    pthread_mutex_unlock(&g_sig_mu);
    if (rfd < 0) return vb(false);
    int64_t tms = args[0].i;
    if (tms < 0) tms = 0;
    if (tms > 60000) tms = 60000;
    SigWaitJob *j = (SigWaitJob *)calloc(1, sizeof(SigWaitJob));
    if (!j) return vb(g_sig_shutdown != 0);
    j->fd = rfd;
    j->timeout_ms = (int)tms;
    if (!rt_dirty_submit_owned(sig_wait_worker, sig_wait_cleanup, j)) {
        return vb(g_sig_shutdown != 0);
    }
    bool got = j->triggered || g_sig_shutdown != 0;
    rt_release();
    return vb(got);
}
