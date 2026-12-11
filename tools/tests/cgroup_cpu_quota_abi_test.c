/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void write_control(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    assert(fd >= 0);
    size_t length = strlen(text);
    assert(write(fd, text, length) == (ssize_t)length);
    assert(close(fd) == 0);
}

static uint64_t monotonic_usec(void)
{
    struct timespec now;
    assert(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000 + (uint64_t)now.tv_nsec / 1000;
}

static void check_quota(const char *group, const char *quota, unsigned workers,
                        unsigned quota_usec, unsigned maximum_percent)
{
    const uint64_t workload_usec = 2000000;
    char path[128];
    assert(mkdir(group, 0755) == 0);
    snprintf(path, sizeof(path), "%s/cpu.max", group);
    write_control(path, quota);

    uint64_t start = monotonic_usec();
    pid_t children[2];
    assert(workers <= sizeof(children) / sizeof(children[0]));
    for (unsigned i = 0; i < workers; ++i) {
        children[i] = fork();
        assert(children[i] >= 0);
        if (!children[i]) {
            snprintf(path, sizeof(path), "%s/cgroup.procs", group);
            write_control(path, "0");
            while (monotonic_usec() - start < workload_usec)
                for (volatile unsigned n = 0; n < 50000; ++n) {}
            _exit(0);
        }
    }
    for (unsigned i = 0; i < workers; ++i) {
        int status;
        assert(waitpid(children[i], &status, 0) == children[i] && WIFEXITED(status) &&
               WEXITSTATUS(status) == 0);
    }
    uint64_t elapsed = monotonic_usec() - start;

    snprintf(path, sizeof(path), "%s/cpu.stat", group);
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    char stats[512];
    ssize_t length = read(fd, stats, sizeof(stats) - 1);
    assert(length > 0);
    stats[length] = 0;
    assert(close(fd) == 0);
    unsigned long long usage, periods, throttled;
    assert(sscanf(stats, "usage_usec %llu", &usage) == 1);
    char *entry = strstr(stats, "nr_periods ");
    assert(entry && sscanf(entry, "nr_periods %llu", &periods) == 1);
    entry = strstr(stats, "nr_throttled ");
    assert(entry && sscanf(entry, "nr_throttled %llu", &throttled) == 1);
    dprintf(STDOUT_FILENO, "%s %s: %u workers, %llu/%llu usec, %llu of %llu periods throttled\n",
            group, quota, workers, usage, (unsigned long long)elapsed, throttled, periods);
    assert(usage && usage * 100 <= elapsed * maximum_percent);
    if (quota_usec) {
        assert(throttled > 0 && periods > 1);
        /* Budget and usage share the scheduler clock. Allow the open window
         * and interrupt latency at the beginning and end of the sample. */
        assert(usage >= periods * quota_usec / 2);
        assert(usage <= (periods + 4) * quota_usec);
    } else {
        assert(throttled == 0);
    }
    assert(rmdir(group) == 0);
}

int main(void)
{
    assert(getpid() == 1);
    assert(mkdir("/run/cgroup", 0755) == 0);
    assert(mount("none", "/run/cgroup", "cgroup2", 0, NULL) == 0);
    write_control("/run/cgroup/cgroup.subtree_control", "+cpu");
    /* Secondary CPUs finish their clock event calibration after PID 1 starts. */
    const struct timespec warmup = {.tv_nsec = 350000000};
    assert(nanosleep(&warmup, NULL) == 0);
    check_quota("/run/cgroup/unlimited", "max", 1, 0, 110);
    check_quota("/run/cgroup/short", "1000 5000", 1, 1000, 27);
    check_quota("/run/cgroup/smp", "1000 5000", 2, 1000, 28);
    check_quota("/run/cgroup/long", "1000 100000", 1, 1000, 4);
    dprintf(STDOUT_FILENO, "PASS Linux cgroup CPU quota, short windows and SMP\n");
    reboot(RB_POWER_OFF);
    return 0;
}
