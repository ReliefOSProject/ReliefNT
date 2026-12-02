/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "[systemd-compat] %s:%d: %s (errno=%d)\n", \
            __func__, __LINE__, #condition, errno); return 1; \
} } while (0)

static int kmsg(void)
{
    int reader = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    int other = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    int writer = open("/dev/kmsg", O_WRONLY | O_NONBLOCK);
    CHECK(reader >= 0 && other >= 0 && writer >= 0);
    char line[8192], same[8192];
    ssize_t size = read(reader, line, sizeof(line) - 1);
    CHECK(size > 0 && read(other, same, sizeof(same)) == size);
    CHECK(!memcmp(line, same, size) && line[size - 1] == '\n');
    line[size] = 0;
    unsigned priority;
    unsigned long long first_sequence, timestamp;
    CHECK(sscanf(line, "%u,%llu,%llu,", &priority, &first_sequence, &timestamp) == 3);
    CHECK(lseek(reader, 0, SEEK_END) == 0 && lseek(other, 0, SEEK_END) == 0);
    CHECK(read(reader, line, sizeof(line)) < 0 && errno == EAGAIN);
    CHECK(lseek(reader, 1, SEEK_SET) < 0 && errno == ESPIPE);
    CHECK(lseek(reader, 0, SEEK_CUR) < 0 && errno == EINVAL);
    struct pollfd descriptor = {.fd = reader, .events = POLLIN};
    CHECK(poll(&descriptor, 1, 0) == 0);
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = reader};
    CHECK(epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, reader, &event) == 0);
    char prefix[] = "<7>", message[] = "reliefnt kmsg probe\\byte\n";
    struct iovec vector[] = {{prefix, sizeof(prefix) - 1}, {message, sizeof(message) - 1}};
    CHECK(writev(writer, vector, 2) == sizeof(prefix) + sizeof(message) - 2);
    CHECK(epoll_wait(epoll, &event, 1, 2000) == 1 && (event.events & EPOLLIN));
    int shared = dup(reader);
    CHECK(shared >= 0);
    unsigned long long sequence;
    do {
        size = read(shared, line, sizeof(line) - 1);
        CHECK(size > 0);
        line[size] = 0;
    } while (!strstr(line, "reliefnt kmsg probe"));
    CHECK(sscanf(line, "%u,%llu,%llu,", &priority, &sequence, &timestamp) == 3);
    CHECK(priority == 15 && sequence > first_sequence);
    CHECK(strstr(line, ";reliefnt kmsg probe\\x5cbyte\n") != NULL);
    CHECK(read(reader, line, sizeof(line)) < 0 && errno == EAGAIN);
    CHECK(read(other, line, 1) < 0 && errno == EINVAL);
    CHECK(close(shared) == 0 && close(epoll) == 0 && close(writer) == 0);
    CHECK(close(other) == 0 && close(reader) == 0);
    return 0;
}

struct acl_value {
    uint32_t version;
    struct { uint16_t tag, perm; uint32_t id; } entries[5];
};

static const char access_acl[] = "system.posix_acl_access";
static const char default_acl[] = "system.posix_acl_default";
static const struct acl_value reader_acl = {2, {
    {1, 7, UINT32_MAX}, {2, 7, 61111}, {4, 0, UINT32_MAX},
    {16, 5, UINT32_MAX}, {32, 0, UINT32_MAX},
}};

static int check_access(const char *path, uid_t uid, int mode, int expected)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (setresgid(uid, uid, uid) || setresuid(uid, uid, uid)) _exit(2);
        int fd = open(path, mode);
        _exit(expected ? fd < 0 && errno == expected ? 0 : 1 : fd >= 0 ? 0 : 1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return 0;
}

static int acl(void)
{
    char dir[] = "/var/tmp/reliefnt-acl-XXXXXX", path[128], inherited[128], subdir[128];
    CHECK(mkdtemp(dir) && chmod(dir, 0755) == 0);
    snprintf(path, sizeof(path), "%s/journal", dir);
    snprintf(inherited, sizeof(inherited), "%s/inherited", dir);
    snprintf(subdir, sizeof(subdir), "%s/subdir", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "j", 1) == 1);
    CHECK(fsetxattr(fd, access_acl, &reader_acl, sizeof(reader_acl), 0) == 0);
    struct acl_value readback, invalid = reader_acl;
    invalid.entries[2].tag = 32;
    CHECK(fsetxattr(fd, access_acl, &invalid, sizeof(invalid), 0) < 0 && errno == EINVAL);
    CHECK(fgetxattr(fd, access_acl, &readback, sizeof(readback)) == sizeof(readback));
    CHECK(readback.entries[1].id == 61111 && readback.entries[3].perm == 5);
    char names[256];
    CHECK(flistxattr(fd, names, sizeof(names)) == sizeof(access_acl) && !strcmp(names, access_acl));
    struct stat metadata;
    CHECK(fstat(fd, &metadata) == 0 && (metadata.st_mode & 0777) == 0750);
    CHECK(check_access(path, 61111, O_RDONLY, 0) == 0);
    CHECK(check_access(path, 61111, O_WRONLY, EACCES) == 0);
    CHECK(check_access(path, 61112, O_RDONLY, EACCES) == 0);
    CHECK(fchmod(fd, 0710) == 0);
    CHECK(check_access(path, 61111, O_RDONLY, EACCES) == 0);
    CHECK(fgetxattr(fd, access_acl, &readback, sizeof(readback)) == sizeof(readback));
    CHECK(readback.entries[1].perm == 7 && readback.entries[3].perm == 1);
    CHECK(fremovexattr(fd, access_acl) == 0);
    CHECK(fgetxattr(fd, access_acl, NULL, 0) < 0 && errno == ENODATA);
    CHECK(close(fd) == 0 && unlink(path) == 0);
    CHECK(setxattr(dir, default_acl, &reader_acl, sizeof(reader_acl), 0) == 0);
    mode_t old_umask = umask(077);
    fd = open(inherited, O_CREAT | O_EXCL | O_RDWR, 0666);
    CHECK(fd >= 0 && close(fd) == 0 && mkdir(subdir, 0777) == 0);
    umask(old_umask);
    CHECK(getxattr(subdir, default_acl, &readback, sizeof(readback)) == sizeof(readback));
    CHECK(stat(inherited, &metadata) == 0 && (metadata.st_mode & 0777) == 0640);
    CHECK(check_access(inherited, 61111, O_RDONLY, 0) == 0);
    CHECK(unlink(inherited) == 0 && rmdir(subdir) == 0 && rmdir(dir) == 0);
    return 0;
}

/* Run only in a disposable guest or private PID namespace. The sender drops
 * all privileges and starts a separate session before the broadcast. */
static int broadcast(void)
{
    CHECK(setsid() >= 0);
    CHECK(setresgid(61111, 61111, 61111) == 0 && setresuid(61111, 61111, 61111) == 0);
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    CHECK(sigprocmask(SIG_BLOCK, &blocked, NULL) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        siginfo_t info;
        alarm(10);
        CHECK(sigwaitinfo(&blocked, &info) == SIGUSR1);
        CHECK(info.si_pid == getppid() && info.si_uid == 61111 && info.si_code == SI_USER);
        return 0;
    }
    int status;
    CHECK(kill(-1, SIGSTOP) == 0);
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(kill(-1, SIGCONT) == 0);
    CHECK(kill(-1, SIGUSR1) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(sigpending(&blocked) == 0 && !sigismember(&blocked, SIGUSR1));
    return 0;
}

int main(void)
{
    int failures = 0;
    struct { const char *name; int (*run)(void); } probes[] = {
        {"kmsg", kmsg}, {"ext ACL", acl}, {"kill broadcast", broadcast},
    };
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); ++i) {
        pid_t child = fork();
        if (!child) { alarm(15); _exit(probes[i].run()); }
        int status;
        int failed = child < 0 || waitpid(child, &status, 0) != child ||
            !WIFEXITED(status) || WEXITSTATUS(status) != 0;
        printf("[systemd-compat] %s %s\n", probes[i].name, failed ? "FAIL" : "PASS");
        failures += failed;
    }
    printf("[systemd-compat] failures=%d\n", failures);
    return failures != 0;
}
