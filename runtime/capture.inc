// Short, read-only tools. Never run a shell or copy the server's environment.
// Four admitted captures own at most 4 MiB stdout + 128 KiB argv storage.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <time.h>

enum { CAPTURE_MAX = 1024 * 1024, CAPTURE_ARGS = 32768, CAPTURE_ARGC = 64 };
static atomic_int capture_count;
typedef struct {
    char storage[CAPTURE_ARGS];
    char *argv[CAPTURE_ARGC + 1];
    char out[CAPTURE_MAX + 1];
    size_t used;
    const char *error;
} Capture;

static void capture_free(void *data) {
    free(data);
    atomic_fetch_sub(&capture_count, 1);
}

static int64_t capture_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

// Make the tool a process group of its own. Cancellation and output overflow
// never signal the scheduler or another concurrently running capture.
static int capture_start(Capture *job, int fd[2], pid_t *pid) {
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if (posix_spawn_file_actions_init(&actions)) return -1;
    if (posix_spawnattr_init(&attr)) {
        posix_spawn_file_actions_destroy(&actions);
        return -1;
    }
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    char *env[] = {"PATH=/usr/bin:/bin", "LC_ALL=C", "GIT_OPTIONAL_LOCKS=0",
                   "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null", NULL};
    int rc = posix_spawnattr_setflags(&attr, flags) ||
             posix_spawnattr_setpgroup(&attr, 0) ||
             posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0) ||
             posix_spawn_file_actions_adddup2(&actions, fd[1], 1) ||
             posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34)
    if (!rc) rc = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
#endif
#endif
    if (!rc) rc = posix_spawn(pid, job->argv[0], &actions, &attr, job->argv, env);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    return rc;
}

static void capture_wait(Capture *job, int fd, pid_t pid) {
    int64_t deadline = capture_now() + 3000;
    struct pollfd reader = {.fd = fd, .events = POLLIN};
    int status;
    while (!job->error) {
        int left = (int)(deadline - capture_now());
        if (left <= 0) {
            job->error = "capture timeout";
            break;
        }
        if (reader.fd < 0) {
            pid_t done = waitpid(pid, &status, WNOHANG);
            if (done == pid) {
                if (!WIFEXITED(status) || WEXITSTATUS(status)) job->error = "command failed";
                return;
            }
            if (done < 0 && errno != EINTR) {
                job->error = "wait failed";
                return;
            }
            if (left > 1) left = 1;
        }
        int ready = poll(&reader, 1, left);
        if (!ready || (ready < 0 && errno == EINTR)) continue;
        if (ready < 0) {
            job->error = "poll failed";
            break;
        }
        ssize_t n = read(fd, job->out + job->used, sizeof job->out - job->used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) job->error = "read failed";
        else if (n == 0) reader.fd = -1;
        else {
            job->used += (size_t)n;
            if (job->used > CAPTURE_MAX) job->error = "output too large";
        }
    }
    kill(-pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

static void capture_job(void *data) {
    Capture *job = data;
    int fd[2];
    pid_t pid;
#ifdef __linux__
    if (pipe2(fd, O_CLOEXEC)) {
#else
    if (pipe(fd)) {
#endif
        job->error = "pipe failed";
        return;
    }
    if (fd[0] < 3 || fd[1] < 3 || fcntl(fd[0], F_SETFD, FD_CLOEXEC) ||
        fcntl(fd[1], F_SETFD, FD_CLOEXEC) || capture_start(job, fd, &pid))
        job->error = "spawn failed";
    close(fd[1]);
    if (!job->error) capture_wait(job, fd[0], pid);
    close(fd[0]);
    if (!job->error && !instar_valid_utf8((const unsigned char *)job->out, job->used))
        job->error = "invalid UTF-8";
}

static V capture_command(V exe, V args) {
    if (v_list_len(args) >= CAPTURE_ARGC || str(exe)[0] != '/')
        return rt_err(vs("expected absolute executable and at most 63 arguments"));
    if (atomic_fetch_add(&capture_count, 1) >= 4) {
        atomic_fetch_sub(&capture_count, 1);
        return rt_err(vs("capture busy"));
    }
    Capture *job = calloc(1, sizeof *job);
    if (!job) {
        capture_free(NULL);
        return rt_err(vs("out of memory"));
    }
    size_t used = 0;
    for (int i = 0; i <= v_list_len(args); i++) {
        V arg = i ? v_list_at(args, i - 1) : exe;
        size_t n = (size_t)size(arg);
        if (n >= sizeof job->storage - used || memchr(str(arg), 0, n)) {
            capture_free(job);
            return rt_err(vs("invalid argument"));
        }
        job->argv[i] = memcpy(job->storage + used, str(arg), n);
        used += n + 1;
    }
    if (!rt_dirty_submit_owned(capture_job, capture_free, job)) return rt_err(vs("dirty pool overloaded"));
    V value = job->error ? rt_err(vs(job->error)) : rt_ok(literal(job->out, job->used));
    rt_release();
    return value;
}
