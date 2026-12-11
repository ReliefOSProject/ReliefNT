/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <linux/mount.h>
#include <linux/nsfs.h>
#include <linux/sched.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static char stack[65536] __attribute__((aligned(16)));
static int initial_ns;

static int namespace_fd(void)
{
    int fd = open("/proc/self/ns/cgroup", O_RDONLY | O_CLOEXEC);
    assert(fd >= 0 && ioctl(fd, NS_GET_NSTYPE) == CLONE_NEWCGROUP);
    return fd;
}

static int put(const char *name, const char *text)
{
    int fd = open(name, O_WRONLY | O_CLOEXEC);
    assert(fd >= 0);
    ssize_t result = write(fd, text, strlen(text));
    int error = errno;
    assert(close(fd) == 0);
    return result >= 0 ? 0 : -error;
}

static void membership(pid_t pid, const char *expected)
{
    char path[128], value[128];
    snprintf(path, sizeof(path), "/proc/%d/cgroup", pid);
    int fd = open(path, O_RDONLY);
    assert(fd >= 0);
    ssize_t count = read(fd, value, sizeof(value) - 1);
    assert(count > 0 && close(fd) == 0);
    value[count] = 0;
    if (strcmp(value, expected))
        dprintf(2, "%s is %s expected %s", path, value, expected);
    assert(!strcmp(value, expected));
}

static void mount_root(const char *point, const char *root)
{
    FILE *info = fopen("/proc/self/mountinfo", "r");
    assert(info);
    char line[4096], actual[128], mountpoint[128];
    int found = 0;
    while (fgets(line, sizeof(line), info)) {
        if (sscanf(line, "%*u %*u %*u:%*u %127s %127s", actual, mountpoint) != 2 ||
            strcmp(mountpoint, point)) continue;
        assert(!strcmp(actual, root) && strstr(line, ",nsdelegate"));
        found = 1;
        break;
    }
    assert(found && fclose(info) == 0);
}

static int child_check(void *new_user)
{
    membership(getpid(), "0::/\n");
    if (new_user) assert(setns(initial_ns, CLONE_NEWCGROUP) == -1 && errno == EPERM);
    return 0;
}

static void wait_success(pid_t child)
{
    int status;
    assert(child > 0 && waitpid(child, &status, 0) == child &&
           WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void)
{
    assert(mount("proc", "/proc", "proc", 0, NULL) == 0 || errno == EBUSY);
    assert(mkdir("/tmp", 0755) == 0 || errno == EEXIST);
    assert(mkdir("/tmp/cgh", 0755) == 0 && mkdir("/tmp/view", 0755) == 0 &&
           mkdir("/tmp/view2", 0755) == 0);
    assert(mount("none", "/tmp/cgh", "cgroup2", 0, "nsdelegate") == 0);
    assert(put("/tmp/cgh/cgroup.subtree_control", "+pids") == 0);
    assert(mkdir("/tmp/cgh/scope", 0755) == 0 && mkdir("/tmp/cgh/sibling", 0755) == 0);
    initial_ns = namespace_fd();
    pid_t outsider = fork();
    assert(outsider >= 0);
    if (!outsider) for (;;) pause();
    assert(put("/tmp/cgh/scope/cgroup.procs", "0") == 0);
    membership(getpid(), "0::/scope\n");
    wait_success(clone(child_check, stack + sizeof(stack), CLONE_NEWCGROUP | SIGCHLD, NULL));
    wait_success(clone(child_check, stack + sizeof(stack),
                       CLONE_NEWUSER | CLONE_NEWCGROUP | SIGCHLD, &initial_ns));
    struct clone_args args = {.flags = CLONE_NEWCGROUP, .exit_signal = SIGCHLD};
    pid_t child = syscall(SYS_clone3, &args, sizeof(args));
    if (!child) _exit(child_check(NULL));
    wait_success(child);
    assert(unshare(CLONE_NEWCGROUP) == 0);
    int inside = namespace_fd();
    struct stat a, b;
    assert(fstat(initial_ns, &a) == 0 && fstat(inside, &b) == 0 && a.st_ino != b.st_ino);
    membership(getpid(), "0::/\n");
    membership(outsider, "0::/..\n");
    assert(mount("none", "/tmp/view", "cgroup2", 0, NULL) == 0);
    assert(stat("/tmp/view", &a) == 0 && stat("/tmp/cgh/scope", &b) == 0);
    assert(a.st_ino == b.st_ino && a.st_dev == b.st_dev);
    assert(access("/tmp/view/sibling", F_OK) == -1 && errno == ENOENT);
    mount_root("/tmp/view", "/");
    mount_root("/tmp/cgh", "/..");
    char pid[32];
    snprintf(pid, sizeof(pid), "%d", outsider);
    assert(put("/tmp/view/cgroup.procs", pid) == -ENOENT);
    assert(put("/tmp/view/pids.max", "100") == -EPERM);
    int context = syscall(SYS_fsopen, "cgroup2", FSOPEN_CLOEXEC);
    assert(context >= 0);
    assert(syscall(SYS_fsconfig, context, FSCONFIG_SET_FLAG, "nsdelegate", NULL, 0) == 0);
    assert(setns(inside, CLONE_NEWIPC) == -1 && errno == EINVAL);
    assert(setns(initial_ns, 0) == 0);
    membership(getpid(), "0::/scope\n");
    mount_root("/tmp/view", "/scope");
    assert(syscall(SYS_fsconfig, context, FSCONFIG_CMD_CREATE, NULL, NULL, 0) == 0);
    int mount_fd = syscall(SYS_fsmount, context, FSMOUNT_CLOEXEC, 0);
    assert(mount_fd >= 0);
    assert(syscall(SYS_move_mount, mount_fd, "", AT_FDCWD, "/tmp/view2", MOVE_MOUNT_F_EMPTY_PATH) == 0);
    assert(close(mount_fd) == 0 && close(context) == 0);
    mount_root("/tmp/view2", "/scope");
    assert(put("/tmp/cgh/sibling/cgroup.procs", "0") == 0);
    assert(setns(inside, CLONE_NEWCGROUP) == 0);
    membership(getpid(), "0::/../sibling\n");
    assert(setns(initial_ns, CLONE_NEWCGROUP) == 0);
    assert(put("/tmp/cgh/cgroup.procs", "0") == 0);
    assert(kill(outsider, SIGKILL) == 0 && waitpid(outsider, NULL, 0) == outsider);
    assert(umount("/tmp/view2") == 0 && umount("/tmp/view") == 0);
    assert(rmdir("/tmp/cgh/scope") == 0 && rmdir("/tmp/cgh/sibling") == 0);
    assert(setns(inside, CLONE_NEWCGROUP) == 0);
    assert(mount("none", "/tmp/view", "cgroup2", 0, NULL) == -1 && errno == ENOENT);
    assert(close(inside) == 0 && close(initial_ns) == 0);
    puts("PASS cgroup namespaces: relative paths, sharing, delegation, capture and lifetime");
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}
