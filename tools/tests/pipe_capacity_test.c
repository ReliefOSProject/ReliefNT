#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/console.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#include "../../kernel/syscall/ipc/ipc.c"

static struct task current;
static struct task_file descriptors[640];
static unsigned descriptor_limit = 640;
static int allocation_budget = -1;
static unsigned live_allocations;
extern int64_t task_pipe_capacity(struct task_file *file, bool setting, uint32_t bytes);
void *kernel_malloc(size_t size)
{
    if (allocation_budget == 0) return NULL;
    if (allocation_budget > 0) --allocation_budget;
    void *memory = malloc(size);
    if (memory) ++live_allocations;
    return memory;
}
void kernel_free(void *memory)
{
    if (memory) {
        assert(live_allocations);
        --live_allocations;
    }
    free(memory);
}
void console_log(enum console_log_level level, const char *format, ...) { (void)level; (void)format; }
void user_unpin_read_page(struct paging_writable_alias *pin) { (void)pin; abort(); }
void kernel_spin_init(struct kernel_spinlock *lock) { lock->state = 0; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags) { (void)lock; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags) { (void)lock; (void)flags; }
void kernel_wait_queue_init(struct kernel_wait_queue *queue) { *queue = (struct kernel_wait_queue){0}; }
uint32_t kernel_wait_queue_wake_all(struct kernel_wait_queue *queue) { (void)queue; return 0; }
void kernel_poll_readiness_notify(void) { }
void kernel_wait_queue_remove(struct kernel_wait_queue *queue, struct task *task) { (void)queue; (void)task; }
uint32_t kernel_wait_queue_wake_satisfied(struct kernel_wait_queue *queue, uint32_t available)
{ (void)queue; (void)available; return 0; }
void kernel_wait_queue_block_current(struct kernel_wait_queue *queue) { (void)queue; abort(); }
void kernel_wait_queue_block_current_minimum(struct kernel_wait_queue *queue, uint32_t minimum)
{ (void)queue; (void)minimum; abort(); }
void vfs_lookup_cache_purge(struct vfs_mount *mount) { (void)mount; }
void user_namespace_put(struct user_namespace *ns) { (void)ns; }
uint32_t sched_current_pid(void) { return 17; }
int sched_signal_user_task(uint32_t pid, int signal) { (void)pid; (void)signal; return 0; }
struct task *sched_current_task(void) { return &current; }
bool user_range_writable(uint64_t address, uint64_t bytes) { return address && bytes; }
int task_allocate_fd(struct task *task, int minimum, struct task_file **out)
{
    (void)task;
    for (unsigned i = minimum; i < descriptor_limit; ++i) {
        if (descriptors[i].used) continue;
        descriptors[i] = (struct task_file){.used = 1};
        *out = &descriptors[i];
        return (int)i;
    }
    return -RELIEFOS_EMFILE;
}
void task_discard_file_fd(struct task *task, int fd)
{
    (void)task;
    task_pipe_release(&descriptors[fd]);
    vfs_path_put(&descriptors[fd].path_ref);
    descriptors[fd] = (struct task_file){0};
}

int main(void)
{
    kernel_objects_init();
    current.uid = current.fsuid = 1000;
    current.fsgid = 1001;
    for (unsigned i = 0; i < 300; ++i) {
        int pair[2] = {-1, -1};
        int ret = syscall_ipc_pipe((uintptr_t)pair);
        if (ret) fprintf(stderr, "pipe %u: %d\n", i, ret);
        assert(!ret && pair[0] == (int)i * 2 && pair[1] == (int)i * 2 + 1);
    }
    struct task_file *read_end = &descriptors[0], *write_end = &descriptors[1];
    assert(read_end->path_ref.mount && write_end->path_ref.mount);
    assert(vfs_path_equal(&read_end->path_ref, &write_end->path_ref));
    struct linux_stat_abi stat;
    struct linux_statfs_abi statfs;
    assert(!vfs_path_stat(&read_end->path_ref, &stat));
    assert((stat.st_mode & (LINUX_S_IFMT | 07777)) == (LINUX_S_IFIFO | 0600));
    assert(stat.st_uid == 1000 && stat.st_gid == 1001 && stat.st_ino);
    char label[64];
    assert(!pipe_path_display(vfs_path_context(&read_end->path_ref),
                              vfs_path_node(&read_end->path_ref), label, sizeof(label)));
    assert(!strcmp(label, "pipe:[1]"));
    assert(!vfs_path_statfs(&read_end->path_ref, &statfs) && statfs.f_type == 0x50495045);
    struct reliefos_permissions permissions = {0640, 1000, 1001};
    assert(!vfs_path_permissions(&read_end->path_ref, &permissions, true));
    assert(!vfs_path_stat(&write_end->path_ref, &stat) && (stat.st_mode & 07777) == 0640);
    struct vfs_path retained = {0};
    vfs_path_get(&read_end->path_ref, &retained);
    int reopened = task_pipe_open(&current, &retained, RELIEFOS_O_RDWR);
    assert(reopened == 600 && vfs_path_equal(&retained, &descriptors[reopened].path_ref));
    assert(task_pipe_write(&descriptors[reopened], "p", 1) == 1);
    char reopened_byte;
    assert(task_pipe_read(read_end, &reopened_byte, 1) == 1 && reopened_byte == 'p');
    task_discard_file_fd(&current, reopened);
    assert(task_pipe_capacity(read_end, false, 0) == 65536);
    assert(task_pipe_capacity(write_end, true, 5000) == 8192);
    assert(task_pipe_available(read_end) == 0 && task_pipe_available(write_end) == 0);
    assert(task_pipe_available(NULL) == -RELIEFOS_EBADF);
    unsigned char bytes[7000], result[7000];
    memset(bytes, 0x5a, sizeof(bytes));
    assert(task_pipe_write(write_end, bytes, sizeof(bytes)) == sizeof(bytes));
    assert(task_pipe_available(read_end) == sizeof(bytes));
    assert(task_pipe_available(write_end) == sizeof(bytes));
    assert(task_pipe_capacity(read_end, true, 4096) == -RELIEFOS_EBUSY);
    assert(task_pipe_capacity(read_end, true, 20000) == 32768);
    assert(task_pipe_read(read_end, result, sizeof(result)) == sizeof(result));
    assert(!memcmp(bytes, result, sizeof(bytes)));
    assert(task_pipe_available(read_end) == 0);
    assert(task_pipe_capacity(write_end, true, 0) == 4096);
    assert(task_pipe_capacity(write_end, true, 1048577) == -RELIEFOS_EPERM);
    assert(task_pipe_capacity(write_end, true, UINT32_MAX) == -RELIEFOS_EINVAL);
    current.cap_effective = 1ULL << CAP_SYS_RESOURCE;
    assert(task_pipe_capacity(write_end, true, 1048577) == 2097152);
    assert(task_pipe_capacity(write_end, true, 4096) == 4096);
    current.cap_effective = 0;
    write_end->flags |= RELIEFOS_O_NONBLOCK;
    assert(task_pipe_write(write_end, bytes, 3000) == 3000);
    assert(task_pipe_write(write_end, bytes, 2000) == -RELIEFOS_EAGAIN);
    assert(task_pipe_read(read_end, result, sizeof(result)) == 3000);
    /* A partial page still occupies the sole Linux pipe slot. */
    assert(task_pipe_write(write_end, bytes, 3000) == 3000);
    assert(task_pipe_read(read_end, result, 2000) == 2000);
    assert(task_pipe_available(read_end) == 1000 && task_pipe_available(write_end) == 1000);
    assert(task_pipe_write(write_end, bytes, 2000) == -RELIEFOS_EAGAIN);
    assert(task_pipe_available(read_end) == 1000);
    assert(task_pipe_read(read_end, result, sizeof(result)) == 1000);
    assert(task_pipe_write(write_end, bytes, 2000) == 2000);
    assert(task_pipe_read(read_end, result, sizeof(result)) == 2000);
    assert(task_pipe_available(read_end) == 0);
    assert(task_pipe_write(write_end, "x", 1) == 1);
    task_discard_file_fd(&current, 0);
    task_discard_file_fd(&current, 1);
    descriptor_limit = 0;
    assert(task_pipe_open(&current, &retained, RELIEFOS_O_RDWR) == -RELIEFOS_EMFILE);
    assert(!((struct pipe_path *)vfs_path_context(&retained))->pipe);
    descriptor_limit = 2;
    assert(task_pipe_open(&current, &retained, RELIEFOS_O_RDWR) == 0);
    assert(task_pipe_available(&descriptors[0]) == 0);
    assert(task_pipe_write(&descriptors[0], "y", 1) == 1);
    assert(task_pipe_read(&descriptors[0], &reopened_byte, 1) == 1 && reopened_byte == 'y');
    assert(task_pipe_open(&current, &retained, RELIEFOS_O_RDONLY | RELIEFOS_O_NONBLOCK |
                          RELIEFOS_O_CLOEXEC) == 1);
    assert((descriptors[1].flags & RELIEFOS_O_NONBLOCK) &&
           (descriptors[1].fd_flags & RELIEFOS_FD_CLOEXEC));
    assert(task_pipe_open(&current, &retained, RELIEFOS_O_WRONLY) == -RELIEFOS_EMFILE);
    task_discard_file_fd(&current, 0);
    task_discard_file_fd(&current, 1);
    vfs_path_put(&retained);
    descriptor_limit = 640;
    for (unsigned i = 2; i < 600; ++i) task_discard_file_fd(&current, (int)i);
    unsigned baseline = live_allocations;
    unsigned failed = 0, succeeded = 0;
    for (int budget = 0; budget < 12; ++budget) {
        int pair[2] = {-1, -1};
        allocation_budget = budget;
        int rc = syscall_ipc_pipe((uintptr_t)pair);
        allocation_budget = -1;
        if (rc == 0) {
            ++succeeded;
            task_discard_file_fd(&current, pair[0]);
            task_discard_file_fd(&current, pair[1]);
        } else {
            ++failed;
            assert(rc == -RELIEFOS_ENOMEM);
            assert(pair[0] == -1 && pair[1] == -1);
        }
        assert(!task_pipes && !pipe_users && live_allocations == baseline);
    }
    assert(failed && succeeded);

    int pair[2];
    assert(!syscall_ipc_pipe((uintptr_t)pair));
    vfs_path_get(&descriptors[pair[0]].path_ref, &retained);
    task_discard_file_fd(&current, pair[0]);
    task_discard_file_fd(&current, pair[1]);
    baseline = live_allocations;
    failed = succeeded = 0;
    for (int budget = 0; budget < 5; ++budget) {
        allocation_budget = budget;
        int fd = task_pipe_open(&current, &retained, RELIEFOS_O_RDWR);
        allocation_budget = -1;
        if (fd >= 0) {
            ++succeeded;
            task_discard_file_fd(&current, fd);
        } else {
            ++failed;
            assert(fd == -RELIEFOS_ENOMEM);
        }
        assert(!((struct pipe_path *)vfs_path_context(&retained))->pipe);
        assert(!task_pipes && !pipe_users && live_allocations == baseline);
    }
    assert(failed && succeeded);
    vfs_path_put(&retained);
    puts("PASS pipe resources: 300 live pipes and final-close reclamation");
}
