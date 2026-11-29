#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../kernel/syscall/fs/locks.c"

static struct task first, second, *current = &first;
#define RECORD_LOCK_WAITERS_TEST 65u
static struct task wait_owner;
static struct task lock_waiters[RECORD_LOCK_WAITERS_TEST];
static struct task_file file = {.used = 1, .flags = LINUX_O_RDWR,
    .node = {.type = RELIEFOS_FS_TYPE_FILE, .volume_id = 1, .first_cluster = 50}};
static struct task_file other_file;
static int allocation_fails;
struct task *sched_current_task(void) { return current; }
struct task_file *task_file_for_fd(struct task *task, int fd)
{ assert(task); return fd == 5 ? &file : fd == 6 ? &other_file : NULL; }
struct task_file *task_file_for_io(struct task *task, int fd)
{ return task_file_for_fd(task, fd); }
bool user_range_ok(uint64_t pointer, uint64_t size) { return pointer > 4096 && size == 32; }
bool user_range_writable(uint64_t pointer, uint64_t size) { return user_range_ok(pointer, size); }
void *kernel_malloc(size_t size) { return allocation_fails ? NULL : malloc(size); }
void kernel_free(void *pointer) { free(pointer); }
int file_can_read(const struct task_file *entry) { return (entry->flags & LINUX_O_ACCMODE) != LINUX_O_WRONLY; }
int file_can_write(const struct task_file *entry) { return (entry->flags & LINUX_O_ACCMODE) != LINUX_O_RDONLY; }
int storage_inode_refresh(struct storage_node *node) { node->size = 100; return 0; }
uint32_t kernel_wait_queue_wake_all(struct kernel_wait_queue *queue) { (void)queue; return 0; }
void kernel_wait_queue_remove(struct kernel_wait_queue *queue, struct task *task)
{ assert(task->waiting_queue == queue); task->waiting_queue = NULL; }
void kernel_wait_queue_block_current(struct kernel_wait_queue *queue) { current->waiting_queue = queue; }
static int request_fd(int fd, unsigned command, short type, long start, long size)
{
    struct native_flock lock = {.type = type, .start = start, .length = size};
    return syscall_record_lock(fd, command, (uintptr_t)&lock);
}
static int request(unsigned command, short type, long start, long size)
{
    return request_fd(5, command, type, start, size);
}

static void test_ofd_record_locks(void)
{
    file.flags = LINUX_O_RDWR;
    other_file = file;
    current = &first;
    assert(request(LINUX_F_OFD_SETLK, LINUX_F_WRLCK, 10, 20) == 0);
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 10, 1) == -LINUX_EAGAIN);
    struct native_flock result = {.type = LINUX_F_WRLCK, .start = 10, .length = 1};
    assert(syscall_record_lock(5, LINUX_F_OFD_GETLK, (uintptr_t)&result) == 0);
    assert(result.type == LINUX_F_UNLCK && result.start == 10 && result.length == 1 && !result.pid);
    result.type = LINUX_F_WRLCK;
    assert(syscall_record_lock(6, LINUX_F_OFD_GETLK, (uintptr_t)&result) == 0);
    assert(result.type == LINUX_F_WRLCK && result.start == 10 && result.length == 20 && result.pid == -1);
    result = (struct native_flock){.type = LINUX_F_WRLCK, .start = 10, .length = 1};
    assert(syscall_record_lock(5, LINUX_F_GETLK, (uintptr_t)&result) == 0 && result.pid == -1);
    const unsigned commands[] = {LINUX_F_OFD_GETLK, LINUX_F_OFD_SETLK, LINUX_F_OFD_SETLKW};
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        result = (struct native_flock){.type = LINUX_F_WRLCK, .start = 50, .length = 1, .pid = 41};
        assert(syscall_record_lock(5, commands[i], (uintptr_t)&result) == -LINUX_EINVAL);
    }
    assert(request(LINUX_F_OFD_SETLK, LINUX_F_RDLCK, 15, 5) == 0);
    assert(request_fd(6, LINUX_F_OFD_SETLK, LINUX_F_RDLCK, 15, 5) == 0);
    assert(request_fd(6, LINUX_F_OFD_SETLK, LINUX_F_WRLCK, 10, 5) == -LINUX_EAGAIN);
    allocation_fails = 1;
    assert(request(LINUX_F_OFD_SETLK, LINUX_F_UNLCK, 10, 5) == -LINUX_ENOLCK);
    allocation_fails = 0;
    syscall_record_locks_close(&first, &file);
    assert(request_fd(6, LINUX_F_OFD_SETLK, LINUX_F_WRLCK, 10, 5) == -LINUX_EAGAIN);
    current = &second;
    assert(request_fd(6, LINUX_F_OFD_SETLKW, LINUX_F_WRLCK, 10, 5) == KERNEL_SYSCALL_BLOCKED);
    current = &first;
    assert(request(LINUX_F_OFD_SETLK, LINUX_F_UNLCK, 0, 0) == 0);
    current = &second;
    assert(request_fd(6, LINUX_F_OFD_SETLKW, LINUX_F_WRLCK, 10, 5) == 0 && !second.waiting_queue);
    assert(request_fd(6, LINUX_F_OFD_SETLK, LINUX_F_UNLCK, 0, 0) == 0);

    current = &first;
    assert(request(LINUX_F_OFD_SETLK, LINUX_F_WRLCK, 0, 1) == 0);
    current = &second;
    assert(request_fd(6, LINUX_F_OFD_SETLK, LINUX_F_WRLCK, 1, 1) == 0);
    current = &first;
    assert(request(LINUX_F_OFD_SETLKW, LINUX_F_WRLCK, 1, 1) == KERNEL_SYSCALL_BLOCKED);
    current = &second;
    assert(request_fd(6, LINUX_F_OFD_SETLKW, LINUX_F_WRLCK, 0, 1) == KERNEL_SYSCALL_BLOCKED);
    assert(request_fd(6, LINUX_F_OFD_SETLK, LINUX_F_UNLCK, 0, 0) == 0);
    current = &first;
    assert(request(LINUX_F_OFD_SETLK, LINUX_F_UNLCK, 0, 0) == 0);
    assert(!pending_count && !first.waiting_queue && !second.waiting_queue);
    puts("PASS OFD ranges: independent owners, POSIX conflicts, PID checks, queries, conversion, OOM and blocking without deadlock detection");
}

static int test_more_than_64_record_lock_waiters(void)
{
    wait_owner.pid = wait_owner.tgid = 100;
    current = &wait_owner;
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 1000, 1) == 0);

    for (unsigned i = 0; i < RECORD_LOCK_WAITERS_TEST; ++i) {
        lock_waiters[i].pid = lock_waiters[i].tgid = 200u + i;
        current = &lock_waiters[i];
        if (pending_count == pending_capacity) {
            allocation_fails = 1;
            int failed_growth = request(LINUX_F_SETLKW, LINUX_F_WRLCK, 1000, 1);
            allocation_fails = 0;
            assert(failed_growth == -LINUX_ENOLCK &&
                   pending_count == pending_capacity &&
                   !lock_waiters[i].waiting_queue);
        }
        int ret = request(LINUX_F_SETLKW, LINUX_F_WRLCK, 1000, 1);
        if (ret != KERNEL_SYSCALL_BLOCKED) {
            fprintf(stderr,
                    "FAIL: record-lock wait registration %u returned %d instead of blocking\n",
                    i, ret);
            for (unsigned j = 0; j < i; ++j) {
                syscall_record_lock_cancel(&lock_waiters[j]);
                lock_waiters[j].waiting_queue = NULL;
            }
            current = &wait_owner;
            (void)request(LINUX_F_SETLK, LINUX_F_UNLCK, 1000, 1);
            return 1;
        }
    }

    for (unsigned i = 0; i < RECORD_LOCK_WAITERS_TEST; ++i) {
        syscall_record_lock_cancel(&lock_waiters[i]);
        lock_waiters[i].waiting_queue = NULL;
    }
    current = &wait_owner;
    assert(request(LINUX_F_SETLK, LINUX_F_UNLCK, 1000, 1) == 0);
    return 0;
}

int main(void)
{
    first.pid = first.tgid = 41;
    second.pid = second.tgid = 42;
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 10, 20) == 0);
    current = &second;
    assert(request(LINUX_F_SETLK, LINUX_F_RDLCK, 20, 1) == -LINUX_EAGAIN);
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 30, 20) == 0);
    current = &first;
    assert(request(LINUX_F_SETLKW, LINUX_F_WRLCK, 30, 1) == KERNEL_SYSCALL_BLOCKED);
    current = &second;
    assert(request(LINUX_F_SETLKW, LINUX_F_WRLCK, 10, 1) == -LINUX_EDEADLK);
    syscall_record_lock_cancel(&first);
    current = &first;
    assert(request(LINUX_F_SETLK, LINUX_F_UNLCK, 15, 5) == 0);
    current = &second;
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 15, 5) == 0);
    allocation_fails = 1;
    assert(request(LINUX_F_SETLK, LINUX_F_UNLCK, 15, 1) == -LINUX_ENOLCK);
    allocation_fails = 0;
    current = &first;
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 15, 1) == -LINUX_EAGAIN);
    syscall_record_locks_close(&second, &file);
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 15, 5) == 0);
    struct native_flock result = {.type = LINUX_F_WRLCK, .start = 20, .length = 1};
    current = &second;
    assert(syscall_record_lock(5, LINUX_F_GETLK, (uintptr_t)&result) == 0);
    assert(result.type == LINUX_F_WRLCK && result.start == 10 && result.length == 20 && result.pid == 41);
    char unaligned[sizeof(result) + 1];
    memcpy(unaligned + 1, &result, sizeof(result));
    assert(syscall_record_lock(5, LINUX_F_GETLK, (uintptr_t)(unaligned + 1)) == 0);
    if (test_more_than_64_record_lock_waiters()) return 1;
    file.flags = LINUX_O_RDONLY;
    assert(request(LINUX_F_SETLK, LINUX_F_WRLCK, 100, 0) == -LINUX_EBADF);
    file.flags = TASK_FILE_FLAG_PATH;
    assert(request(LINUX_F_GETLK, LINUX_F_RDLCK, 100, 0) == -LINUX_EBADF);
    syscall_record_locks_close(&first, &file);
    test_ofd_record_locks();
    puts("PASS production record locks: 65 pending requests, conflict, split/merge, stable owner, deadlock, close, ENOLCK rollback and unaligned ABI");
}
