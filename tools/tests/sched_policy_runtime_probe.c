/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

struct probe_sched_attr {
    uint32_t size, policy;
    uint64_t flags;
    int32_t nice;
    uint32_t priority;
    uint64_t runtime, deadline, period;
    uint32_t util_min, util_max;
};

#define RESET_ON_FORK 1U
#define KEEP_POLICY 8U
#define KEEP_PARAMS 16U
#define CHECK(test) do { if (!(test)) { \
    printf("FAIL line=%d %s errno=%d\n", __LINE__, #test, errno); \
    if (getpid() == 1) reboot(RB_POWER_OFF); \
    _exit(1); \
} } while (0)

static int get_attr(void *attr, unsigned size)
{
    return syscall(SYS_sched_getattr, 0, attr, size, 0);
}

static int set_attr(struct probe_sched_attr *attr)
{
    return syscall(SYS_sched_setattr, 0, attr, 0);
}

static void wait_success(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_inheritance(int legacy)
{
    struct sched_param param = {0};
    struct probe_sched_attr attr = {.size = sizeof(attr), .policy = SCHED_BATCH,
        .runtime = legacy ? 0 : 3000000, .flags = RESET_ON_FORK};
    CHECK(set_attr(&attr) == 0);
    CHECK(sched_getscheduler(0) == (SCHED_BATCH | SCHED_RESET_ON_FORK));
    CHECK(sched_setparam(0, &param) == 0);
    CHECK(sched_getscheduler(0) == (SCHED_BATCH | SCHED_RESET_ON_FORK));
    if (getuid() == 0) {
        CHECK(setuid(1000) == 0);
        CHECK(sched_setscheduler(0, SCHED_BATCH, &param) == -1 && errno == EPERM);
    }
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(sched_getscheduler(0) == SCHED_BATCH);
        CHECK(get_attr(&attr, sizeof(attr)) == 0);
        CHECK(attr.policy == SCHED_BATCH && attr.flags == 0);
        if (!legacy) CHECK(attr.runtime > 0 && attr.runtime != 3000000);
        CHECK(sched_setscheduler(0, SCHED_OTHER, &param) == 0);
        _exit(0);
    }
    wait_success(child);
    CHECK(sched_getscheduler(0) == (SCHED_BATCH | SCHED_RESET_ON_FORK));
}

int main(int argc, char **argv)
{
    int guest = getpid() == 1;
    int legacy = argc == 2 && strcmp(argv[1], "--legacy-linux") == 0;
    if (guest) {
        int tty = open("/dev/ttyS0", O_WRONLY);
        if (tty >= 0) {
            CHECK(dup2(tty, 1) == 1 && dup2(tty, 2) == 2);
            if (tty > 2) close(tty);
        }
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sched_param param = {0};
    struct probe_sched_attr attr;
    CHECK(sched_setscheduler(0, SCHED_BATCH, &param) == 0);
    CHECK(sched_getscheduler(0) == SCHED_BATCH);
    CHECK(sched_getparam(0, &param) == 0 && param.sched_priority == 0);
    CHECK(sched_get_priority_min(SCHED_BATCH) == 0 && sched_get_priority_max(SCHED_BATCH) == 0);
    param.sched_priority = 1;
    CHECK(sched_setparam(0, &param) == -1 && errno == EINVAL);
    param.sched_priority = 0;
    CHECK(sched_setparam(0, &param) == 0 && sched_getscheduler(0) == SCHED_BATCH);
    CHECK(get_attr(&attr, sizeof(attr)) == 0 && attr.policy == SCHED_BATCH);
    CHECK(attr.size == sizeof(attr) && attr.priority == 0);
    CHECK(syscall(SYS_sched_getscheduler, -1) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_sched_getparam, 0, NULL) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_sched_setscheduler, 0, -1, &param) == -1 && errno == EINVAL);

    unsigned char extended[80];
    memset(extended, 0xa5, sizeof(extended));
    CHECK(get_attr(extended, sizeof(extended)) == 0);
    CHECK(((struct probe_sched_attr *)extended)->size == sizeof(attr));
    for (unsigned i = sizeof(attr); i < sizeof(extended); ++i) CHECK(extended[i] == 0xa5);
    memset(extended, 0xa5, sizeof(extended));
    CHECK(get_attr(extended, 48) == 0);
    CHECK(((struct probe_sched_attr *)extended)->size == 48);
    for (unsigned i = 48; i < sizeof(extended); ++i) CHECK(extended[i] == 0xa5);
    CHECK(get_attr(&attr, 4097) == -1 && errno == EINVAL);

    memset(extended, 0, sizeof(extended));
    struct probe_sched_attr *large = (struct probe_sched_attr *)extended;
    large->size = sizeof(extended);
    large->policy = SCHED_BATCH;
    CHECK(set_attr(large) == 0);
    extended[79] = 1;
    CHECK(set_attr(large) == -1 && errno == E2BIG);
    CHECK(large->size == sizeof(attr));
    attr = (struct probe_sched_attr){.size = 1};
    CHECK(set_attr(&attr) == -1 && errno == E2BIG && attr.size == sizeof(attr));
    attr = (struct probe_sched_attr){.size = 0, .policy = SCHED_BATCH};
    CHECK(set_attr(&attr) == 0);
    attr.size = sizeof(attr);
    attr.flags = 1ULL << 63;
    CHECK(set_attr(&attr) == -1 && errno == EINVAL);
    if (!legacy) {
        attr.flags = KEEP_POLICY | KEEP_PARAMS;
        attr.policy = SCHED_FIFO;
        attr.priority = 99;
        CHECK(set_attr(&attr) == -1 && errno == EINVAL);
        attr.priority = 0;
        CHECK(set_attr(&attr) == 0 && sched_getscheduler(0) == SCHED_BATCH);
        attr.flags = KEEP_PARAMS;
        attr.policy = SCHED_OTHER;
        CHECK(set_attr(&attr) == 0 && sched_getscheduler(0) == SCHED_BATCH);
        attr = (struct probe_sched_attr){.size = sizeof(attr), .policy = SCHED_BATCH,
            .runtime = 1};
        CHECK(set_attr(&attr) == 0);
        CHECK(get_attr(&attr, sizeof(attr)) == 0 && attr.runtime == 100000);
        attr.runtime = UINT64_MAX;
        CHECK(set_attr(&attr) == 0);
        CHECK(get_attr(&attr, sizeof(attr)) == 0 && attr.runtime == 100000000);
        CHECK(sched_setscheduler(0, SCHED_OTHER, &param) == 0);
        CHECK(get_attr(&attr, sizeof(attr)) == 0 && attr.runtime == 100000000);
        struct timespec interval;
        CHECK(sched_rr_get_interval(0, &interval) == 0);
        printf("fair rr interval sec=%ld ns=%ld\n", interval.tv_sec, interval.tv_nsec);
        CHECK(interval.tv_sec == 0 && interval.tv_nsec > 0 && interval.tv_nsec <= 100000000);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(get_attr(&attr, sizeof(attr)) == 0 && attr.runtime == 100000000);
            _exit(0);
        }
        wait_success(child);
    }

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        attr = (struct probe_sched_attr){.size = sizeof(attr), .policy = SCHED_BATCH,
            .nice = 99};
        CHECK(set_attr(&attr) == 0 && getpriority(PRIO_PROCESS, 0) == 19);
        CHECK(get_attr(&attr, sizeof(attr)) == 0 && attr.nice == 19);
        _exit(0);
    }
    wait_success(child);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        check_inheritance(legacy);
        _exit(0);
    }
    wait_success(child);
    CHECK(sched_setscheduler(0, SCHED_OTHER, &param) == 0);
    puts("PASS sched-batch completed");
    if (guest) {
        reboot(RB_POWER_OFF);
        for (;;) pause();
    }
    return 0;
}
