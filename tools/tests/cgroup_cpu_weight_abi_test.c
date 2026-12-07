/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char hierarchy[] = "/run/cgroup";

static int control_open(const char *group, const char *file, int flags)
{
    char path[128];
    assert(snprintf(path, sizeof(path), "%s/%s/%s", hierarchy, group, file) < (int)sizeof(path));
    return open(path, flags);
}

static void control_write(const char *group, const char *file, const char *text, int error)
{
    int fd = control_open(group, file, O_WRONLY);
    assert(fd >= 0);
    size_t length = strlen(text);
    ssize_t result = write(fd, text, length);
    assert(error ? result == -1 && errno == error : result == (ssize_t)length);
    assert(close(fd) == 0);
}

static void control_read(const char *group, const char *file, char *text, size_t capacity)
{
    int fd = control_open(group, file, O_RDONLY);
    assert(fd >= 0);
    ssize_t length = read(fd, text, capacity - 1);
    assert(length > 0 && (size_t)length < capacity - 1);
    text[length] = 0;
    assert(close(fd) == 0);
}

static void expect_control(const char *group, const char *file, const char *expected)
{
    char text[64];
    control_read(group, file, text, sizeof(text));
    assert(!strcmp(text, expected));
}

static void group_dir(const char *group, int create)
{
    char path[128];
    assert(snprintf(path, sizeof(path), "%s/%s", hierarchy, group) < (int)sizeof(path));
    assert((create ? mkdir(path, 0755) : rmdir(path)) == 0);
}

static void delay_ms(unsigned milliseconds)
{
    struct timespec delay = {.tv_sec = milliseconds / 1000,
        .tv_nsec = (long)(milliseconds % 1000) * 1000000};
    assert(nanosleep(&delay, NULL) == 0);
}

static unsigned long long usage(const char *group)
{
    char text[512];
    unsigned long long usec;
    control_read(group, "cpu.stat", text, sizeof(text));
    assert(sscanf(text, "usage_usec %llu", &usec) == 1);
    return usec;
}

static pid_t worker(const char *group, unsigned cpu)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid) return pid;
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    CPU_SET(cpu, &cpus);
    assert(sched_setaffinity(0, sizeof(cpus), &cpus) == 0);
    control_write(group, "cgroup.procs", "0", 0);
    for (;;) __asm__ volatile("pause" ::: "memory");
}

static void stop_worker(pid_t pid)
{
    int status;
    assert(kill(pid, SIGTERM) == 0);
    assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
}

static void expect_ratio(const char *phase, unsigned long long large,
                         unsigned long long small, unsigned minimum, unsigned maximum)
{
    dprintf(STDOUT_FILENO, "%s: %llu to %llu usec\n", phase, large, small);
    assert(large && small && large * 100 >= small * minimum && large * 100 <= small * maximum);
}

int main(void)
{
    assert(getpid() == 1);
    assert(mkdir(hierarchy, 0755) == 0);
    assert(mount("none", hierarchy, "cgroup2", 0, NULL) == 0);
    assert(control_open("", "cpu.weight", O_RDONLY) < 0 && errno == ENOENT);
    group_dir("left", 1);
    group_dir("right", 1);
    assert(control_open("left", "cpu.weight", O_RDONLY) < 0 && errno == ENOENT);
    control_write("", "cgroup.subtree_control", "+cpu", 0);
    expect_control("left", "cpu.weight", "100\n");
    expect_control("left", "cpu.weight.nice", "0\n");
    control_write("left", "cpu.weight", "0", ERANGE);
    control_write("left", "cpu.weight", "10001", ERANGE);
    control_write("left", "cpu.weight", "99 junk", EINVAL);
    control_write("left", "cpu.weight.nice", "-21", ERANGE);
    control_write("left", "cpu.weight.nice", "-5", 0);
    expect_control("left", "cpu.weight.nice", "-5\n");
    expect_control("left", "cpu.weight", "305\n");
    control_write("left", "cpu.weight", "0x12c", 0);
    expect_control("left", "cpu.weight", "300\n");
    control_write("right", "cgroup.subtree_control", "+cpu", 0);
    group_dir("right/first", 1);
    group_dir("right/second", 1);
    delay_ms(400);

    pid_t left = worker("left", 0);
    pid_t first = worker("right/first", 0);
    pid_t second = worker("right/second", 0);
    delay_ms(2100);
    expect_ratio("weighted siblings with unequal task counts", usage("left"), usage("right"), 220, 390);
    expect_ratio("equal nested groups", usage("right/first"), usage("right/second"), 68, 147);

    control_write("left", "cpu.weight", "100", 0);
    pid_t migrated = left;
    char pid_text[32];
    snprintf(pid_text, sizeof(pid_text), "%d", migrated);
    control_write("right/second", "cgroup.procs", pid_text, 0);
    pid_t competing = worker("left", 0);
    left = worker("left", 1);
    pid_t remote = worker("right/first", 1);
    delay_ms(100);
    unsigned long long before_left = usage("left"), before_right = usage("right");
    delay_ms(2000);
    expect_ratio("equal groups across both CPUs after migration", usage("left") - before_left,
                 usage("right") - before_right, 65, 154);
    stop_worker(first);
    stop_worker(second);
    stop_worker(competing);
    stop_worker(left);
    stop_worker(remote);
    stop_worker(migrated);

    group_dir("right/first", 0);
    group_dir("right/second", 0);
    control_write("right", "cgroup.subtree_control", "-cpu", 0);
    control_write("left", "cpu.weight", "400", 0);
    control_write("", "cgroup.subtree_control", "-cpu", 0);
    assert(control_open("left", "cpu.weight", O_RDONLY) < 0 && errno == ENOENT);
    control_write("", "cgroup.subtree_control", "+cpu", 0);
    expect_control("left", "cpu.weight", "100\n");
    group_dir("left", 0);
    group_dir("right", 0);
    dprintf(STDOUT_FILENO, "PASS Linux cgroup CPU weights, hierarchy, migration and SMP\n");
    reboot(RB_POWER_OFF);
    return 0;
}
