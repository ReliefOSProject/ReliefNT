/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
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

static char root[128], parent[128], leaf[128], peer[128], empty[128];
static pid_t child;
static _Atomic uint64_t *progress;

static void cleanup(void)
{
    if (child > 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
    if (*empty) rmdir(empty);
    if (*leaf) rmdir(leaf);
    if (*peer) rmdir(peer);
    if (*parent) rmdir(parent);
    if (*root) rmdir(root);
    if (getpid() == 1) reboot(RB_POWER_OFF);
}

static void fail(const char *expression, int line)
{
    dprintf(STDERR_FILENO, "FAIL cgroup-freeze line=%d errno=%d %s\n", line, errno, expression);
    exit(1);
}

#define CHECK(expression) do { if (!(expression)) fail(#expression, __LINE__); } while (0)

static void path_join(char *out, size_t size, const char *group, const char *name)
{
    int length = snprintf(out, size, "%s/%s", group, name);
    CHECK(length > 0 && (size_t)length < size);
}

static void make_group(char *path, size_t size, const char *above, const char *name)
{
    path_join(path, size, above, name);
    CHECK(mkdir(path, 0755) == 0);
}

static int open_control(const char *group, const char *file, int flags)
{
    char path[192];
    path_join(path, sizeof(path), group, file);
    int fd = open(path, flags | O_CLOEXEC);
    CHECK(fd >= 0);
    return fd;
}

static void command(const char *group, const char *file, const char *text)
{
    int fd = open_control(group, file, O_WRONLY);
    CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    CHECK(close(fd) == 0);
}

static void check_freeze_request(const char *group, char expected)
{
    int fd = open_control(group, "cgroup.freeze", O_RDONLY);
    char bytes[3];
    CHECK(read(fd, bytes, sizeof(bytes)) == 2 && bytes[0] == expected && bytes[1] == '\n');
    CHECK(close(fd) == 0);
}

static void check_events(int fd, const char *expected)
{
    char bytes[64];
    ssize_t length = pread(fd, bytes, sizeof(bytes) - 1, 0);
    CHECK(length > 0);
    bytes[length] = '\0';
    CHECK(strcmp(bytes, expected) == 0);
}

static void wait_event(int fd)
{
    struct pollfd event = {.fd = fd, .events = POLLPRI};
    CHECK(poll(&event, 1, 3000) == 1 && (event.revents & POLLPRI));
}

static void check_no_event(int fd)
{
    struct pollfd event = {.fd = fd, .events = POLLPRI};
    CHECK(poll(&event, 1, 0) == 0);
}

static void sleep_ms(long ms)
{
    struct timespec interval = {.tv_nsec = ms * 1000000L};
    CHECK(nanosleep(&interval, NULL) == 0);
}

static void wait_progress(void)
{
    uint64_t before = atomic_load_explicit(progress, memory_order_relaxed);
    for (unsigned i = 0; i < 300; ++i) {
        if (atomic_load_explicit(progress, memory_order_relaxed) != before) return;
        sleep_ms(10);
    }
    CHECK(0 && "worker never made progress");
}

static void check_still(void)
{
    uint64_t before = atomic_load_explicit(progress, memory_order_relaxed);
    sleep_ms(40);
    CHECK(atomic_load_explicit(progress, memory_order_relaxed) == before);
}

int main(void)
{
    CHECK(atexit(cleanup) == 0);
    const char *mountpoint = "/sys/fs/cgroup";
    if (getpid() == 1) {
        mountpoint = "/cg";
        CHECK(mount("none", mountpoint, "cgroup2", 0, NULL) == 0);
        errno = 0;
        CHECK(open("/cg/cgroup.freeze", O_RDONLY) == -1 && errno == ENOENT);
    }
    path_join(root, sizeof(root), mountpoint, "reliefnt-freeze.XXXXXX");
    CHECK(mkdtemp(root));
    make_group(parent, sizeof(parent), root, "parent");
    make_group(leaf, sizeof(leaf), parent, "leaf");
    make_group(peer, sizeof(peer), root, "peer");
    progress = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(progress != MAP_FAILED);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        for (;;) atomic_fetch_add_explicit(progress, 1, memory_order_relaxed);
    }
    char pid[24];
    CHECK(snprintf(pid, sizeof(pid), "%d", child) > 0);
    command(leaf, "cgroup.procs", pid);
    wait_progress();
    int events = open_control(parent, "cgroup.events", O_RDONLY);
    int leaf_events = open_control(leaf, "cgroup.events", O_RDONLY);
    check_events(events, "populated 1\nfrozen 0\n");
    check_no_event(events);
    command(parent, "cgroup.freeze", "1\n");
    wait_event(events);
    check_events(events, "populated 1\nfrozen 1\n");
    check_no_event(events);
    check_freeze_request(leaf, '0');
    check_events(leaf_events, "populated 1\nfrozen 1\n");
    check_still();
    make_group(empty, sizeof(empty), parent, "empty");
    int empty_events = open_control(empty, "cgroup.events", O_RDONLY);
    check_events(empty_events, "populated 0\nfrozen 1\n");
    CHECK(close(empty_events) == 0);
    puts("PASS cgroup-freeze SMP quiescence, event polling and inherited state");

    command(leaf, "cgroup.freeze", "1");
    command(parent, "cgroup.freeze", "0");
    wait_event(events);
    check_events(events, "populated 1\nfrozen 0\n");
    check_freeze_request(leaf, '1');
    check_events(leaf_events, "populated 1\nfrozen 1\n");
    check_still();
    command(peer, "cgroup.procs", pid);
    wait_progress();
    command(leaf, "cgroup.procs", pid);
    check_events(leaf_events, "populated 1\nfrozen 1\n");
    check_still();
    command(leaf, "cgroup.freeze", "0");
    wait_event(leaf_events);
    check_events(leaf_events, "populated 1\nfrozen 0\n");
    wait_progress();
    puts("PASS cgroup-freeze local requests, migration and thaw");

    command(parent, "cgroup.freeze", "1");
    wait_event(events);
    CHECK(kill(child, SIGKILL) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    child = 0;
    CHECK(close(events) == 0 && close(leaf_events) == 0);
    fflush(stdout);
    dprintf(STDOUT_FILENO, "PASS cgroup-freeze completed\n");
    return 0;
}
