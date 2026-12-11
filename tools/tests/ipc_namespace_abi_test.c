/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/nsfs.h>
#include <linux/sched.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/reboot.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static const key_t key = 0x249801;
static int original;
static int queue, sem, segment;
static volatile unsigned *mapping;
static char stack[65536] __attribute__((aligned(16)));

static int ipc_handle(void)
{
    int fd = open("/proc/self/ns/ipc", O_RDONLY | O_CLOEXEC);
    assert(fd >= 0 && ioctl(fd, NS_GET_NSTYPE) == CLONE_NEWIPC);
    return fd;
}

static void empty_namespace(void)
{
    struct msqid_ds msg;
    struct shmid_ds shm;
    errno = 0;
    assert(msgget(key, 0) == -1 && errno == ENOENT);
    assert(semget(key, 0, 0) == -1 && errno == ENOENT);
    assert(shmget(key, 0, 0) == -1 && errno == ENOENT);
    assert(msgctl(queue, IPC_STAT, &msg) == -1 && errno == EINVAL);
    assert(semctl(sem, 0, GETVAL) == -1 && errno == EINVAL);
    assert(shmctl(segment, IPC_STAT, &shm) == -1 && errno == EINVAL);
    assert(*mapping == 0xa31de41u);
}

static int child_checks(void *new_user)
{
    empty_namespace();
    if (new_user) assert(setns(original, CLONE_NEWIPC) == -1 && errno == EPERM);
    int fd = ipc_handle();
    struct stat current, previous;
    assert(fstat(fd, &current) == 0 && fstat(original, &previous) == 0);
    assert(current.st_dev == previous.st_dev && current.st_ino != previous.st_ino);
    assert(close(fd) == 0);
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
    original = ipc_handle();
    char label[64];
    ssize_t length = readlink("/proc/self/ns/ipc", label, sizeof(label));
    assert(length > 6 && !memcmp(label, "ipc:[", 5) && label[length - 1] == ']');
    queue = msgget(key, IPC_CREAT | IPC_EXCL | 0600);
    sem = semget(key, 1, IPC_CREAT | IPC_EXCL | 0600);
    segment = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    assert(queue >= 0 && sem >= 0 && segment >= 0);
    mapping = shmat(segment, NULL, 0);
    assert(mapping != (void *)-1);
    *mapping = 0xa31de41u;
    assert(semctl(sem, 0, SETVAL, 1) == 0);
    struct sembuf undo = {.sem_op = -1, .sem_flg = SEM_UNDO};
    assert(semop(sem, &undo, 1) == 0 && semctl(sem, 0, GETVAL) == 0);
    assert(clone(child_checks, stack + sizeof(stack), CLONE_NEWIPC | CLONE_SYSVSEM | SIGCHLD,
                 NULL) == -1 && errno == EINVAL);
    wait_success(clone(child_checks, stack + sizeof(stack), CLONE_NEWIPC | SIGCHLD, NULL));
    wait_success(clone(child_checks, stack + sizeof(stack), CLONE_NEWUSER | CLONE_NEWIPC | SIGCHLD,
                       &original));
    struct clone_args args = {.flags = CLONE_NEWIPC, .exit_signal = SIGCHLD};
    pid_t child = syscall(SYS_clone3, &args, sizeof(args));
    if (child == 0) _exit(child_checks(NULL));
    wait_success(child);
    assert(unshare(CLONE_NEWIPC) == 0);
    empty_namespace();
    int new_ns = ipc_handle();
    int new_queue = msgget(key, IPC_CREAT | IPC_EXCL | 0600);
    int new_segment = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
    assert(new_queue >= 0 && new_segment >= 0);
    volatile unsigned *new_mapping = shmat(new_segment, NULL, 0);
    assert(new_mapping != (void *)-1 && *new_mapping == 0);
    *new_mapping = 0x389fa7u;
    assert(setns(new_ns, CLONE_NEWNET) == -1 && errno == EINVAL);
    assert(setns(original, 0) == 0);
    assert(semctl(sem, 0, GETVAL) == 1);
    assert(msgget(key, 0) == queue && shmget(key, 0, 0) == segment);
    assert(setns(new_ns, CLONE_NEWIPC) == 0);
    assert(msgget(key, 0) == new_queue && shmget(key, 0, 0) == new_segment);
    assert(shmdt((const void *)new_mapping) == 0);
    assert(setns(original, CLONE_NEWIPC) == 0);
    assert(setns(new_ns, CLONE_NEWIPC) == 0);
    assert(msgget(key, 0) == new_queue && shmget(key, 0, 0) == new_segment);
    new_mapping = shmat(new_segment, NULL, 0);
    assert(new_mapping != (void *)-1 && *new_mapping == 0x389fa7u);
    assert(close(new_ns) == 0 && setns(original, CLONE_NEWIPC) == 0);
    assert(*new_mapping == 0x389fa7u && shmdt((const void *)new_mapping) == 0);
    assert(shmdt((const void *)mapping) == 0 && shmctl(segment, IPC_RMID, NULL) == 0);
    assert(semctl(sem, 0, IPC_RMID) == 0 && msgctl(queue, IPC_RMID, NULL) == 0);
    assert(close(original) == 0);
    puts("PASS IPC namespace isolation, owner checks, SEM_UNDO, nsfs lifetime and detached mappings");
    fflush(stdout);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}
