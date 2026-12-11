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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROOT "/cg"
#define PARENT ROOT "/parent"
#define LEAF PARENT "/leaf"
#define CACHE_FILE "/disk/data"

enum { page_size = 4096, mib = 1024 * 1024, cache_size = 8 * mib };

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
    report("FAIL memory-high line=%d errno=%d %s\n", line, errno, expression);
    if (worker > 0) kill(worker, SIGKILL);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    _exit(1);
}

#define CHECK(expression) do { if (!(expression)) fail(#expression, __LINE__); } while (0)

static int control_open(const char *group, const char *file, int flags)
{
    char path[128];
    int length = snprintf(path, sizeof(path), "%s/%s", group, file);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    return open(path, flags | O_CLOEXEC);
}

static void control_write(const char *group, const char *file, const char *value, int flags)
{
    int fd = control_open(group, file, O_WRONLY | flags);
    CHECK(fd >= 0);
    CHECK(write(fd, value, strlen(value)) == (ssize_t)strlen(value));
    CHECK(close(fd) == 0);
}

static void control_read(int fd, char *text, size_t size)
{
    ssize_t length = pread(fd, text, size - 1, 0);
    CHECK(length > 0);
    text[length] = '\0';
}

static uint64_t counter(int fd, const char *key)
{
    char text[4096];
    control_read(fd, text, sizeof(text));
    for (char *line = text; line;) {
        size_t length = strlen(key);
        if (!strncmp(line, key, length) && line[length] == ' ')
            return strtoull(line + length + 1, NULL, 10);
        char *end = strchr(line, '\n');
        line = end ? end + 1 : NULL;
    }
    fail(key, __LINE__);
    return 0;
}

static void check_value(const char *group, const char *file, const char *expected)
{
    int fd = control_open(group, file, O_RDONLY);
    CHECK(fd >= 0);
    char text[64];
    control_read(fd, text, sizeof(text));
    CHECK(!strcmp(text, expected));
    CHECK(close(fd) == 0);
}

static void check_event(int fd, int timeout_ms)
{
    struct pollfd event = {.fd = fd, .events = POLLPRI};
    CHECK(poll(&event, 1, timeout_ms) == (timeout_ms ? 1 : 0));
    if (timeout_ms) CHECK((event.revents & (POLLERR | POLLPRI)) == (POLLERR | POLLPRI));
}

static void wait_worker(void)
{
    int status;
    CHECK(waitpid(worker, &status, 0) == worker);
    worker = 0;
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_reclaim(void)
{
    worker = fork();
    CHECK(worker >= 0);
    if (!worker) {
        control_write(LEAF, "cgroup.procs", "0", 0);
        int source = open(CACHE_FILE, O_RDONLY | O_CLOEXEC);
        CHECK(source >= 0);
        const volatile unsigned char *file = mmap(NULL, cache_size, PROT_READ, MAP_SHARED, source, 0);
        CHECK(file != MAP_FAILED);
        for (size_t offset = 0; offset < cache_size; offset += page_size) {
            unsigned char byte = file[offset];
            (void)byte;
        }
        CHECK(munmap((void *)file, cache_size) == 0);
        CHECK(close(source) == 0);
        _exit(0);
    }
    wait_worker();
    int stat = control_open(LEAF, "memory.stat", O_RDONLY);
    int events = control_open(LEAF, "memory.events.local", O_RDONLY);
    CHECK(stat >= 0 && events >= 0);
    uint64_t before = counter(stat, "file");
    report("memory-high cache before=%llu bytes\n", (unsigned long long)before);
    CHECK(before >= cache_size);
    control_write(LEAF, "memory.high", "2M", O_NONBLOCK);
    uint64_t nonblocking = counter(stat, "file");
    report("memory-high cache after nonblocking write=%llu bytes\n", (unsigned long long)nonblocking);
    CHECK(nonblocking >= before);
    CHECK(counter(events, "high") == 0);
    control_write(LEAF, "memory.high", "2M", 0);
    uint64_t after = counter(stat, "file");
    report("memory-high cache after blocking write=%llu bytes\n", (unsigned long long)after);
    CHECK(after < before && after <= 2 * mib);
    CHECK(counter(events, "oom") == 0 && counter(events, "oom_kill") == 0);
    CHECK(close(stat) == 0 && close(events) == 0);
    control_write(LEAF, "memory.high", "max", 0);
    report("PASS memory-high blocking cache reclaim and nonblocking limit write\n");
}

static void touch(volatile unsigned char *bytes, size_t first, size_t end)
{
    for (size_t offset = first; offset < end; offset += page_size)
        bytes[offset] = (unsigned char)(offset / page_size);
}

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec now;
    CHECK(clock_gettime(clock, &now) == 0);
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

static void check_throttle(const char *limit_group)
{
    int ready[2], start[2];
    CHECK(pipe(ready) == 0 && pipe(start) == 0);
    worker = fork();
    CHECK(worker >= 0);
    if (!worker) {
        CHECK(close(ready[0]) == 0 && close(start[1]) == 0);
        control_write(LEAF, "cgroup.procs", "0", 0);
        volatile unsigned char *area = mmap(NULL, 3 * mib, PROT_READ | PROT_WRITE,
                                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(area != MAP_FAILED);
        touch(area, 0, 2 * mib);
        CHECK(write(ready[1], "r", 1) == 1);
        char byte;
        CHECK(read(start[0], &byte, 1) == 1);

        uint64_t wall = clock_ns(CLOCK_MONOTONIC);
        uint64_t cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
        touch(area, 2 * mib, 2 * mib + 512 * 1024);
        uint64_t spent = clock_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;
        uint64_t elapsed = clock_ns(CLOCK_MONOTONIC) - wall;
        report("memory-high allocating wall=%llu ns cpu=%llu ns\n",
               (unsigned long long)elapsed, (unsigned long long)spent);
        CHECK(elapsed > spent + 20000000);
        for (size_t offset = 0; offset < 2 * mib + 512 * 1024; offset += page_size)
            CHECK(area[offset] == (unsigned char)(offset / page_size));
        CHECK(write(ready[1], "d", 1) == 1);
        CHECK(read(start[0], &byte, 1) == 1);
        _exit(0);
    }
    CHECK(close(ready[1]) == 0 && close(start[0]) == 0);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1 && byte == 'r');
    int event = control_open(limit_group, "memory.events.local", O_RDONLY);
    int parent_event = control_open(PARENT, "memory.events", O_RDONLY);
    int unaffected = control_open(!strcmp(limit_group, PARENT) ? LEAF : PARENT,
                                  "memory.events.local", O_RDONLY);
    CHECK(event >= 0 && parent_event >= 0 && unaffected >= 0);
    uint64_t high = counter(event, "high");
    uint64_t parent_high = counter(parent_event, "high");
    uint64_t other_high = counter(unaffected, "high");
    check_event(event, 0);
    check_event(parent_event, 0);
    control_write(limit_group, "memory.high", "2M", O_NONBLOCK);
    CHECK(counter(event, "high") == high);
    CHECK(write(start[1], "g", 1) == 1);
    check_event(event, 15000);
    check_event(parent_event, 15000);
    CHECK(read(ready[0], &byte, 1) == 1 && byte == 'd');
    CHECK(counter(event, "high") > high);
    CHECK(counter(parent_event, "high") > parent_high);
    CHECK(counter(unaffected, "high") == other_high);
    CHECK(counter(event, "oom") == 0 && counter(event, "oom_kill") == 0);
    check_event(event, 0);
    control_write(limit_group, "memory.high", "max", 0);
    CHECK(write(start[1], "q", 1) == 1);
    wait_worker();
    CHECK(close(event) == 0 && close(parent_event) == 0 && close(unaffected) == 0);
    CHECK(close(ready[0]) == 0 && close(start[1]) == 0);
    report("PASS memory-high allocator throttle and events at %s\n", limit_group);
}

static void check_controller_disable(void)
{
    int limit = control_open(LEAF, "memory.high", O_RDWR);
    int events = control_open(LEAF, "memory.events.local", O_RDONLY);
    CHECK(limit >= 0 && events >= 0);
    (void)counter(events, "high");
    check_event(events, 0);
    control_write(PARENT, "cgroup.subtree_control", "-memory", 0);
    CHECK(control_open(LEAF, "memory.high", O_RDONLY) == -1 && errno == ENOENT);
    check_event(events, 1000);
    CHECK(pread(limit, (char[32]){0}, 32, 0) == -1 && errno == ENODEV);
    CHECK(write(limit, "0", 1) == -1 && errno == ENODEV);
    control_write(PARENT, "cgroup.subtree_control", "+memory", 0);
    check_value(LEAF, "memory.high", "max\n");
    CHECK(write(limit, "0", 1) == -1 && errno == ENODEV);
    CHECK(close(limit) == 0 && close(events) == 0);
    report("PASS memory-high controller retirement and reactivation\n");
}

int main(int argc, char **argv)
{
    const char *disk = argc > 1 ? argv[1] : "/dev/vda";
    const char *filesystem = argc > 2 ? argv[2] : "ext4";
    CHECK(getpid() == 1);
    if (access(disk, F_OK) < 0) CHECK(mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) == 0);
    int serial = open("/dev/ttyS0", O_WRONLY | O_CLOEXEC);
    if (serial >= 0) {
        CHECK(dup2(serial, STDOUT_FILENO) >= 0 && dup2(serial, STDERR_FILENO) >= 0);
        if (serial > STDERR_FILENO) CHECK(close(serial) == 0);
    }
    CHECK(mount("none", ROOT, "cgroup2", 0, NULL) == 0);
    CHECK(control_open(ROOT, "memory.high", O_RDONLY) == -1 && errno == ENOENT);
    control_write(ROOT, "cgroup.subtree_control", "+memory", 0);
    CHECK(mkdir(PARENT, 0755) == 0 && mkdir(LEAF, 0755) == 0);
    CHECK(control_open(LEAF, "memory.high", O_RDONLY) == -1 && errno == ENOENT);
    control_write(PARENT, "cgroup.subtree_control", "+memory", 0);
    check_value(LEAF, "memory.high", "max\n");
    control_write(LEAF, "memory.high", " 1048577\n", 0);
    check_value(LEAF, "memory.high", "1048576\n");
    int fd = control_open(LEAF, "memory.high", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "junk", 4) == -1 && errno == EINVAL);
    CHECK(close(fd) == 0);
    check_value(LEAF, "memory.high", "1048576\n");
    check_value(LEAF, "memory.max", "max\n");
    control_write(LEAF, "memory.high", "max", 0);
    report("PASS memory-high visibility, parsing and page rounding\n");

    CHECK(mount(disk, "/disk", filesystem, MS_RDONLY, NULL) == 0);
    check_reclaim();
    CHECK(umount("/disk") == 0);
    check_throttle(PARENT);
    check_throttle(LEAF);
    check_controller_disable();
    CHECK(rmdir(LEAF) == 0 && rmdir(PARENT) == 0);
    report("PASS memory-high completed\n");
    reboot(RB_POWER_OFF);
    return 0;
}
