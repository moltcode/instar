// Measure the same entry points a developer uses. Include CLI + process startup.
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;

static double now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        abort();
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static double once(char *const argv[]) {
    posix_spawn_file_actions_t a;
    pid_t pid;
    if (posix_spawn_file_actions_init(&a) ||
        posix_spawn_file_actions_addopen(&a, 1, "/dev/null", O_WRONLY, 0))
        abort();
    double start = now();
    int rc = posix_spawn(&pid, argv[0], &a, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&a);
    int status;
    if (rc || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "benchmark failed: %s %s\n", argv[0], argv[1]);
        exit(1);
    }
    return now() - start;
}

static int by_duration(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static void measure(const char *name, char *const argv[]) {
    double samples[9];
    printf("%-25s first %7.2f ms |", name, once(argv));
    for (int i = 0; i < 9; i++) {
        samples[i] = once(argv);
        printf(" %.2f", samples[i]);
    }
    qsort(samples, 9, sizeof(double), by_duration);
    printf(" | median %.2f ms\n", samples[4]);
    fflush(stdout);
}

int main(void) {
    measure("check mailbox", (char *[]){"./instar", "check", "examples/mailbox.ins", NULL});
    measure("fresh mailbox build -O0", (char *[]){"./instar", "build", "examples/mailbox.ins", "-o",
                                                  "bin/bench-program", NULL});
    unlink("bin/bench-program");
    measure("run mailbox", (char *[]){"./instar", "run", "examples/mailbox.ins", NULL});
    measure("whole Instar test suite", (char *[]){"./instar", "test", NULL});
    measure("select from warm suite", (char *[]){"./instar", "test", "--filter", "selective", NULL});
    measure("workspace check", (char *[]){"./instar", "check", "examples/workspace_gateway", NULL});
    measure("gateway ETF workflow", (char *[]){"./instar", "test", "examples/workspace_gateway", NULL});
    measure("compiler source to C", (char *[]){"bin/instarc", "tool", "bin/compiler.ins", NULL});
}
