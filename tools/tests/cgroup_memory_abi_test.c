/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define HIERARCHY "/run/cgroup"
#define PARENT HIERARCHY "/parent"
#define LEAF PARENT "/leaf"
#define OTHER HIERARCHY "/other"

enum { page_size = 4096, memory_size = 8 * 1024 * 1024 };

static int control_open(const char *group, const char *name, int flags)
{
    char path[256];
    int length = snprintf(path, sizeof(path), "%s/%s", group, name);
    assert(length > 0 && (size_t)length < sizeof(path));
    return open(path, flags | O_CLOEXEC);
}

static void write_control(const char *group, const char *name, const char *value)
{
    int fd = control_open(group, name, O_WRONLY);
    assert(fd >= 0);
    ssize_t length = (ssize_t)strlen(value);
    assert(write(fd, value, (size_t)length) == length);
    assert(close(fd) == 0);
}

static uint64_t read_control(const char *group, const char *name, const char *key)
{
    char text[4096];
    int fd = control_open(group, name, O_RDONLY);
    assert(fd >= 0);
    ssize_t length = read(fd, text, sizeof(text) - 1);
    assert(length > 0);
    text[length] = 0;
    assert(close(fd) == 0);
    char *value = text;
    if (key) {
        do {
            if (strncmp(value, key, strlen(key)) == 0 && value[strlen(key)] == ' ')
                return strtoull(value + strlen(key) + 1, NULL, 10);
            value = strchr(value, '\n');
        } while (value && *++value);
        if (strcmp(key, "kernel") == 0) return UINT64_MAX;
        fprintf(stderr, "%s/%s missing key %s\n", group, name, key);
        abort();
    }
    return strtoull(value, NULL, 10);
}

static void touch(volatile unsigned char *bytes, size_t size)
{
    for (size_t offset = 0; offset < size; offset += page_size)
        bytes[offset] = (unsigned char)(offset / page_size);
}

static void check_accounting(void)
{
    write_control(LEAF, "cgroup.procs", "0");
    uint64_t start = read_control(LEAF, "memory.current", NULL);
    uint64_t anon_start = read_control(LEAF, "memory.stat", "anon");
    unsigned char *anon = mmap(NULL, memory_size, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(anon != MAP_FAILED);
    touch(anon, memory_size);
    uint64_t anon_charge = read_control(LEAF, "memory.stat", "anon");
    assert(anon_charge >= anon_start + memory_size);
    assert(read_control(LEAF, "memory.stat", "pagetables") > 0);
    int fd = memfd_create("cg-shared", MFD_CLOEXEC);
    assert(fd >= 0 && ftruncate(fd, memory_size) == 0);
    uint64_t file_start = read_control(LEAF, "memory.stat", "file");
    uint64_t shmem_start = read_control(LEAF, "memory.stat", "shmem");
    unsigned char *shared = mmap(NULL, memory_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(shared != MAP_FAILED);
    touch(shared, memory_size);
    assert(read_control(LEAF, "memory.stat", "file") >= file_start + memory_size);
    assert(read_control(LEAF, "memory.stat", "shmem") >= shmem_start + memory_size);
    int pipe_fds[2];
    uint64_t kernel_start = read_control(LEAF, "memory.stat", "kernel");
    assert(pipe(pipe_fds) == 0 && write(pipe_fds[1], "pipe", 4) == 4);
    if (kernel_start != UINT64_MAX) assert(read_control(LEAF, "memory.stat", "kernel") > kernel_start);
    assert(close(pipe_fds[0]) == 0 && close(pipe_fds[1]) == 0);
    uint64_t before = read_control(LEAF, "memory.current", NULL);
    uint64_t parent = read_control(PARENT, "memory.current", NULL);
    dprintf(STDOUT_FILENO, "anon=%llu shared=%llu group=%llu ancestor=%llu\n",
            (unsigned long long)anon_charge, (unsigned long long)(shmem_start + memory_size),
            (unsigned long long)before, (unsigned long long)parent);
    assert(before >= start + 2 * memory_size && parent + page_size >= before);
    write_control(OTHER, "cgroup.procs", "0");
    assert(read_control(OTHER, "memory.stat", "shmem") == 0);
    assert(read_control(LEAF, "memory.stat", "shmem") >= shmem_start + memory_size);
    unsigned char *alias = mmap(NULL, memory_size, PROT_READ, MAP_SHARED, fd, 0);
    assert(alias != MAP_FAILED);
    for (size_t offset = 0; offset < memory_size; offset += page_size)
        assert(alias[offset] == (unsigned char)(offset / page_size));
    assert(read_control(OTHER, "memory.stat", "shmem") == 0);
    assert(munmap(alias, memory_size) == 0 && munmap(shared, memory_size) == 0);
    assert(close(fd) == 0 && munmap(anon, memory_size) == 0);
    assert(read_control(LEAF, "memory.stat", "anon") < anon_charge);
    assert(read_control(LEAF, "memory.stat", "shmem") < shmem_start + memory_size);
    write_control(HIERARCHY, "cgroup.procs", "0");
}

static void check_oom(void)
{
    write_control(PARENT, "memory.max", "4194305");
    assert(read_control(PARENT, "memory.max", NULL) == 4194304);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        write_control(LEAF, "cgroup.procs", "0");
        unsigned char *bytes = mmap(NULL, memory_size, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(bytes != MAP_FAILED);
        touch(bytes, memory_size);
        _exit(1);
    }
    int status = 0;
    alarm(45);
    assert(waitpid(child, &status, 0) == child);
    alarm(0);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(read_control(PARENT, "memory.events.local", "max"));
    assert(read_control(PARENT, "memory.events", "oom"));
    assert(read_control(PARENT, "memory.events", "oom_kill"));
    assert(read_control(LEAF, "memory.events.local", "oom_kill"));
    assert(read_control(OTHER, "memory.events", "oom_kill") == 0);
    write_control(PARENT, "memory.max", "max");
}

static void check_lower_limit(void)
{
    int ready[2], done[2];
    assert(pipe(ready) == 0 && pipe(done) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        write_control(LEAF, "cgroup.procs", "0");
        unsigned char *bytes = mmap(NULL, memory_size, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(bytes != MAP_FAILED);
        touch(bytes, memory_size);
        assert(write(ready[1], "r", 1) == 1);
        char byte;
        assert(read(done[0], &byte, 1) == 1);
        _exit(1);
    }
    char byte;
    assert(read(ready[0], &byte, 1) == 1);
    assert(read_control(PARENT, "memory.current", NULL) >= memory_size);
    alarm(45);
    write_control(PARENT, "memory.max", "4M");
    assert(read_control(PARENT, "memory.max", NULL) == 4194304);
    assert(read_control(PARENT, "memory.current", NULL) <= 4194304);
    int status;
    assert(waitpid(child, &status, 0) == child);
    alarm(0);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(close(ready[0]) == 0 && close(ready[1]) == 0);
    assert(close(done[0]) == 0 && close(done[1]) == 0);
    write_control(PARENT, "memory.max", "max");
    dprintf(STDOUT_FILENO, "PASS Linux cgroup memory.max lowers a populated ancestor limit\n");
}

int main(void)
{
    assert(getpid() == 1);
    assert(mkdir(HIERARCHY, 0755) == 0);
    assert(mount("none", HIERARCHY, "cgroup2", 0, NULL) == 0);
    int root = control_open(HIERARCHY, "memory.max", O_RDONLY);
    assert(root < 0 && errno == ENOENT);
    write_control(HIERARCHY, "cgroup.subtree_control", "+memory");
    assert(mkdir(PARENT, 0755) == 0 && mkdir(OTHER, 0755) == 0);
    write_control(PARENT, "cgroup.subtree_control", "+memory");
    assert(mkdir(LEAF, 0755) == 0);
    check_accounting();
    check_oom();
    check_lower_limit();
    assert(rmdir(LEAF) == 0 && rmdir(PARENT) == 0 && rmdir(OTHER) == 0);
    dprintf(STDOUT_FILENO, "PASS Linux cgroup memory accounting, migration and hierarchical OOM\n");
    reboot(RB_POWER_OFF);
    return 0;
}
