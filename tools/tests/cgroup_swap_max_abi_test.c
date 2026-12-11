/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROOT "/cg"
#define PARENT ROOT "/parent"
#define LEAF PARENT "/leaf"

enum { page_size = 4096, mib = 1024 * 1024, working_set = 6 * mib };
static pid_t worker;

static void report(const char *format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    int count = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (count <= 0 || (size_t)count >= sizeof(line)) return;
    for (size_t offset = 0; offset < (size_t)count;) {
        ssize_t written = write(STDOUT_FILENO, line + offset, (size_t)count - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) break;
        offset += (size_t)written;
    }
}

static void fail(const char *expression, int line)
{
    report("FAIL memory-swap-max line=%d errno=%d %s\n", line, errno, expression);
    if (worker > 0) kill(worker, SIGKILL);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    _exit(1);
}

#define CHECK(expression) do { if (!(expression)) fail(#expression, __LINE__); } while (0)

static int control_open(const char *group, const char *name, int flags)
{
    char path[128];
    int length = snprintf(path, sizeof(path), "%s/%s", group, name);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    return open(path, flags | O_CLOEXEC);
}

static void control_write(const char *group, const char *name, const char *value)
{
    int fd = control_open(group, name, O_WRONLY);
    CHECK(fd >= 0);
    CHECK(write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    CHECK(close(fd) == 0);
}

static void control_read(int fd, char *text, size_t size)
{
    ssize_t read = pread(fd, text, size - 1, 0);
    CHECK(read > 0);
    text[read] = '\0';
}

static uint64_t swap_usage(const char *group)
{
    int fd = control_open(group, "memory.swap.current", O_RDONLY);
    char usage[64];
    CHECK(fd >= 0);
    control_read(fd, usage, sizeof(usage));
    CHECK(close(fd) == 0);
    return strtoull(usage, NULL, 10);
}

static void check_limit(const char *group, const char *expected)
{
    int fd = control_open(group, "memory.swap.max", O_RDONLY);
    char value[64];
    CHECK(fd >= 0);
    control_read(fd, value, sizeof(value));
    CHECK(close(fd) == 0 && !strcmp(value, expected));
}

static void check_events(int fd, uint64_t *max, uint64_t *failures)
{
    char value[128];
    unsigned long long high, quota, failed;
    control_read(fd, value, sizeof(value));
    CHECK(sscanf(value, "high %llu\nmax %llu\nfail %llu",
                 &high, &quota, &failed) == 3);
    CHECK(high == 0 && failed >= quota);
    *max = quota;
    *failures = failed;
}

static void run_case(const char *disk, const char *limit_group, int shared)
{
    int ready[2], start[2];
    CHECK(pipe(ready) == 0 && pipe(start) == 0);
    worker = fork();
    CHECK(worker >= 0);
    if (!worker) {
        CHECK(close(ready[0]) == 0 && close(start[1]) == 0);
        control_write(LEAF, "cgroup.procs", "0");
        int fd = -1;
        int flags = MAP_PRIVATE | MAP_ANONYMOUS;
        if (shared) {
            fd = memfd_create("cgroup-swap", MFD_CLOEXEC);
            CHECK(fd >= 0 && ftruncate(fd, working_set) == 0);
            flags = MAP_SHARED;
        }
        volatile unsigned char *bytes = mmap(NULL, working_set, PROT_READ | PROT_WRITE,
                                             flags, fd, 0);
        CHECK(bytes != MAP_FAILED);
        for (size_t offset = 0; offset < working_set; offset += page_size)
            bytes[offset] = (unsigned char)(1 + offset / page_size % 251);
        CHECK(write(ready[1], "r", 1) == 1);
        char byte;
        CHECK(read(start[0], &byte, 1) == 1);
        for (size_t offset = 0; offset < working_set; offset += page_size)
            CHECK(bytes[offset] == (unsigned char)(1 + offset / page_size % 251));
        CHECK(munmap((void *)bytes, working_set) == 0);
        if (shared) CHECK(close(fd) == 0);
        _exit(0);
    }
    CHECK(close(ready[1]) == 0 && close(start[0]) == 0);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1 && byte == 'r');
    CHECK(swap_usage(LEAF) == 0);
    int event = control_open(PARENT, "memory.swap.events", O_RDONLY);
    int watch = control_open(PARENT, "memory.swap.events", O_RDONLY);
    CHECK(event >= 0 && watch >= 0);
    uint64_t quota_before, fail_before, quota_after, fail_after;
    check_events(event, &quota_before, &fail_before);
    check_events(watch, &quota_after, &fail_after);
    struct pollfd poll_event = {.fd = watch, .events = POLLPRI};
    CHECK(poll(&poll_event, 1, 0) == 0);
    control_write(limit_group, "memory.swap.max", "0");
    control_write(PARENT, "memory.high", "1M");
    CHECK(swap_usage(LEAF) == 0 && swap_usage(PARENT) == 0);
    check_events(event, &quota_after, &fail_after);
    if (quota_after > quota_before) {
        CHECK(fail_after > fail_before);
        CHECK(poll(&poll_event, 1, 1000) == 1);
        CHECK((poll_event.revents & (POLLPRI | POLLERR)) == (POLLPRI | POLLERR));
    }
    control_write(limit_group, "memory.swap.max", "2097153");
    check_limit(limit_group, "2097152\n");
    control_write(PARENT, "memory.high", "1M");
    uint64_t used = swap_usage(LEAF);
    report("memory-swap-max %s usage=%llu limit-events=%llu\n",
           shared ? "memfd" : "private anonymous", (unsigned long long)used,
           (unsigned long long)(quota_after - quota_before));
    CHECK(used > 0 && used <= 2 * mib && swap_usage(PARENT) == used);
    control_write(limit_group, "memory.swap.max", "0");
    CHECK(swap_usage(LEAF) == used);
    control_write(PARENT, "memory.high", "max");
    if (shared) {
        CHECK(swapoff(disk) == 0);
        CHECK(swap_usage(LEAF) == 0 && swap_usage(PARENT) == 0);
    }
    CHECK(write(start[1], "q", 1) == 1);
    int status;
    CHECK(waitpid(worker, &status, 0) == worker);
    worker = 0;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(swap_usage(LEAF) == 0 && swap_usage(PARENT) == 0);
    control_write(limit_group, "memory.swap.max", "max");
    CHECK(close(event) == 0 && close(watch) == 0 && close(ready[0]) == 0 && close(start[1]) == 0);
}

int main(int argc, char **argv)
{
    const char *disk = argc > 1 ? argv[1] : "/dev/vda";
    CHECK(getpid() == 1);
    if (access(disk, F_OK) < 0) CHECK(mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) == 0);
    int serial = open("/dev/ttyS0", O_WRONLY | O_CLOEXEC);
    if (serial >= 0) {
        CHECK(dup2(serial, STDOUT_FILENO) >= 0 && dup2(serial, STDERR_FILENO) >= 0);
        if (serial > STDERR_FILENO) CHECK(close(serial) == 0);
    }
    CHECK(mount("none", ROOT, "cgroup2", 0, NULL) == 0);
    CHECK(control_open(ROOT, "memory.swap.max", O_RDONLY) == -1 && errno == ENOENT);
    CHECK(mkdir(PARENT, 0755) == 0 && mkdir(LEAF, 0755) == 0);
    CHECK(control_open(PARENT, "memory.swap.max", O_RDONLY) == -1 && errno == ENOENT);
    control_write(ROOT, "cgroup.subtree_control", "+memory");
    control_write(PARENT, "cgroup.subtree_control", "+memory");
    check_limit(PARENT, "max\n");
    check_limit(LEAF, "max\n");
    int fd = control_open(LEAF, "memory.swap.max", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "-1", 2) == -1 && errno == EINVAL);
    CHECK(close(fd) == 0);
    check_limit(LEAF, "max\n");
    CHECK(swapon(disk, 0) == 0);
    run_case(disk, PARENT, 0);
    run_case(disk, LEAF, 1);
    CHECK(rmdir(LEAF) == 0 && rmdir(PARENT) == 0);
    report("PASS memory-swap-max completed\n");
    reboot(RB_POWER_OFF);
    return 0;
}
