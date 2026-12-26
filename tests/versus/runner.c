// Linux wait4 can include RSS from before exec. Spawn from this small native
// process so the Python scorecard's heap does not set the measurement floor.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>

extern char **environ;

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: versus-run STATS_FD COMMAND [ARGS...]\n");
        return 1;
    }
    int stats = atoi(argv[1]);
    if (fcntl(stats, F_SETFD, FD_CLOEXEC) == -1) {
        perror("versus-run: stats fd");
        return 1;
    }

    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    // Inherit the launcher's process group so the Python guard covers the
    // command and its descendants.
    pid_t child;
    int error = posix_spawnp(&child, argv[2], NULL, NULL, argv + 2, environ);
    if (error) {
        fprintf(stderr, "versus-run: %s: %s\n", argv[2], strerror(error));
        return 1;
    }
    int status;
    struct rusage usage;
    pid_t waited;
    do {
        waited = wait4(child, &status, 0, &usage);
    } while (waited == -1 && errno == EINTR);
    if (waited == -1) {
        perror("versus-run: wait4");
        return 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &end);

    double wall_ms = (end.tv_sec - start.tv_sec) * 1000.0
                   + (end.tv_nsec - start.tv_nsec) / 1000000.0;
    double cpu_ms = (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000.0
                  + (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000.0;
    if (dprintf(stats, "%d %.6f %.6f %ld\n", status, wall_ms, cpu_ms, usage.ru_maxrss) < 0) {
        perror("versus-run: write stats");
        return 1;
    }
    return 0;
}
