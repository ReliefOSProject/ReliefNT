#ifdef CONFIG_SWAP
#include <reliefnt/memory_pressure.h>
/* Standalone descriptor fixtures may omit the pressure engine. */
extern void memory_wait_cancel(struct task_struct *) __attribute__((weak));
#endif
#include <reliefnt/export.h>
#include <linux/cred.h>
#include "../internal.h"
#include <reliefnt/module.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/fsnotify.h>
#include <reliefnt/fsnotify_vfs.h>
#include <reliefnt/fuse.h>
#include <linux/inotify.h>

/* Standalone descriptor fixtures may omit the inotify core. */
extern void fsnotify_put(struct fsnotify_instance *) __attribute__((weak));

struct landlock_ruleset;
/** @brief Release the canonical ruleset if this fixture includes Landlock.
 * @param ruleset Owned mutable ruleset whose descriptor is retiring. */
extern void landlock_ruleset_free(struct landlock_ruleset *ruleset) __attribute__((weak));

/** @brief Release backing resources after the final file reference was dropped. */
static int __fput(struct task_file *file)
{
    if (!file || !file->used) {
        return 0;
    }
    if (file->proc_counted) {
        proc_account_file(-1);
        file->proc_counted = false;
    }
    task_epoll_remove_file_description(file);
    if (file->filp.f_op && !file->character_file) {
        const struct file_operations *ops = file->filp.f_op;
        if (ops->release) ops->release(file->filp.f_inode, &file->filp);
        fops_put(ops);
        file->filp.f_op = NULL;
    }
    syscall_flock_release_owner(file);
    syscall_record_locks_release(file);
    if (file->notify_open && file->filp.f_path.mnt && vfs_notify_event) {
        vfs_notify_event(&file->filp.f_path, file_can_write(file) ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE);
        file->notify_open = false;
    }
    struct character_file *character_file=file->character_file;file->character_file=NULL;
    character_file_close(character_file,file);
    struct vfs_open_file *provider_file=file->provider_file;file->provider_file=NULL;
    vfs_file_close(provider_file);
    if(file->inode_write_access)storage_inode_write_put(file->inode);
    file->inode_write_access=false;
    int result = storage_inode_put(file->inode);
    file->inode = NULL;
    task_pipe_release(file);
    task_socket_release(file);
    task_inet_release(file);
    task_shm_release(file);
    if ((file->flags & TASK_FILE_FLAG_EPOLL) && file->aux) {
        task_epoll_destroy((struct task_epoll *)(uintptr_t)file->aux);
    }
    if ((file->flags & TASK_FILE_FLAG_TIMERFD) && file->aux) {
        kernel_free((void *)(uintptr_t)file->aux);
    }
    if (file->kind == TASK_FILE_KIND_INOTIFY && file->aux && fsnotify_put)
        fsnotify_put((struct fsnotify_instance *)(uintptr_t)file->aux);
    if (file->kind == TASK_FILE_KIND_PIDFD)
        sched_task_pidfd_put((struct pid *)(uintptr_t)file->aux);
    if (file->kind == TASK_FILE_KIND_LANDLOCK && file->aux && landlock_ruleset_free)
        landlock_ruleset_free((struct landlock_ruleset *)(uintptr_t)file->aux);
    if(file->mount_write_access)vfs_path_write_put(&file->filp.f_path);
    file->mount_write_access=false;
    if (file->filp.f_mode & FMODE_NEED_UNMOUNT) dissolve_on_fput(file->filp.f_path.mnt);
    vfs_path_put(&file->filp.f_path);
    file->used = 0;
    file->kind = 0;
    file->landlock_denied = 0;
    file->node.type = 0;
    file->node.flags = 0;
    file->node.first_cluster = 0;
    file->node.volume_id = 0;
    file->node.size = 0;
    put_cred(file->filp.f_cred);
    file->filp = (struct file){0};
    file->file_inode = (struct inode){0};
    file->aux = 0;
    file->aux2 = 0;
    file->read_cursor = (struct storage_read_cursor){0};
    file->flags = 0;
    file->flock_type = 0;
    file->path[0] = 0;
    return result;
}

struct task_file *task_file_get(struct task_file *source)
{
    if (!source || !source->used) return NULL;
    atomic_long_inc(&source->filp.f_count);
    return source;
}
/** @brief Give a canonical OFD an independent reference to its actual path.
 * @param file Live descriptor or canonical OFD without an attachment writer
 * charge, borrowed under execution ownership.
 * @param path Borrowed held path or NULL to detach a former binding.
 * Retains before releasing, so rebinding to the same pair is safe. No allocation;
 * final backend release may perform I/O and runs without a mount graph lock.
 */
void task_file_bind_path(struct task_file *file,const struct path *path)
{
    if (!file || !file->used || file->mount_write_access) return;
    struct path next={0};vfs_path_get(path,&next);
    struct path old=file->filp.f_path;file->filp.f_path=next;vfs_path_put(&old);
}

int task_file_put_result(struct task_file *file)
{
    if (!file || !atomic_long_dec_and_test(&file->filp.f_count)) return 0;
    int rc = __fput(file);
    kernel_free(file);
    return rc;
}

void task_file_put(struct task_file *file)
{
    (void)task_file_put_result(file);
}

void syscall_release_task_files(struct task_struct *task)
{
    if (!task || !task->files) return;
    struct files_struct *files = task->files;
    if (atomic_read(&files->count) == 1) {
        net_close_owner_sockets(task->pid);
        for (unsigned int i = 0; i < files_fdtable(files)->max_fds; ++i)
            if (files_lookup_fd_raw(files, i)) task_discard_file_fd(task, i);
    }
    task->files = NULL;
    put_files_struct(files);
}
/**
 * @brief Resolve the stable OFD bound to the current syscall or descriptor.
 * @param task Current task; NULL returns NULL.
 * @param fd Linux descriptor number whose in-flight syscall pin may override lookup.
 * @return Borrowed stable file description, or NULL when the descriptor is not a file.
 * @note Caller serializes with descriptor mutation; the returned pointer is not retained.
 */
struct task_file *task_file_for_io(struct task_struct *task, int fd)
{
    return task && task->syscall_file && task->syscall_fd == fd
        ? task->syscall_file : task_file_for_fd(task, fd);
}

/**
 * @brief Drop the private endpoint of an interrupted FIFO open.
 * @param task Task under the kernel execution lock; NULL is accepted.
 */
void task_fifo_cancel(struct task_struct *task)
{
    if (!task || !task->fifo_open_file) return;
    struct task_file *file = task->fifo_open_file;
    task->fifo_open_file = NULL;
    if (file->proc_counted)
        proc_account_file(-1);
    task_pipe_release(file);
    (void)storage_inode_put(file->inode);
    vfs_path_put(&file->filp.f_path);
    kernel_free(file);
}


/** @brief Cancel task-owned lookup/I/O state and drop the stable syscall OFD.
 * @param task Owner under the execution transaction, nullable.
 * Unlinks the wait record and drains active ordinary/directory/vector I/O before
 * any provider reference can retire. Retires imported vectors after draining.
 * Drains/retires a two-OFD transfer and its staging bytes before copied
 * lookup text and root/dirfd references, then cancels module
 * read denial and pending record-lock waits before releasing the OFD/inode; final resource
 * callbacks may perform I/O. Signals, call replacement and exit share this path.
 */
void task_release_syscall_file(struct task_struct *task)
{
    if (!task) return;
#ifdef CONFIG_SWAP
    if (task->regular_io.active && task->syscall_file_number == LINUX_SYS_READ &&
        memory_wait_cancel)
        memory_wait_cancel(task);
#endif
    if(task->waiting_queue)kernel_wait_queue_remove(task->waiting_queue,task);
#ifdef CONFIG_FUSE_FS
    fuse_task_cancel(task);
    if (task->fuse_closing) {
        struct task_file *closing=task->fuse_closing;
        task->fuse_closing=NULL;
        task_file_put(closing);
    }
#endif
    if(task->regular_io.active || task->vector_io) {
        task->regular_io.active=false;storage_drain_task_io(task->pid);
    }
    task_regular_io_stage_cancel(task);
    task_vector_cancel(task);
#ifdef CONFIG_SWAP
    task_socket_stage_cancel(task);
#endif
    if (task->tcp_receive.active) task_socket_cancel_receive(task);
    task_transfer_cancel(task);
    task_lookup_scope_cancel(task);
    module_file_cancel(task);
    syscall_record_lock_cancel(task);
    task_sysv_msg_cancel(task);
    task_sysv_sem_cancel(task);
    task_fifo_cancel(task);
    if (task->syscall_file_state_release) {
        void (*release)(void *) = task->syscall_file_state_release;
        void *state = task->syscall_file_state;
        task->syscall_file_state_release = NULL;
        task->syscall_file_state = NULL;
        release(state);
    }
    struct task_file *file = task->syscall_file;
    task->syscall_file = NULL;
    if (file && file->io_owner == task->pid) file->io_owner = 0;
    __builtin_memset(&task->regular_io, 0, sizeof(task->regular_io));
    task->signalfd_waiting = false;
    task->signalfd_wait_mask = 0;
    if (task->signalfd_vectors && task->signalfd_vectors != task->signalfd_fast_vectors)
        kernel_free(task->signalfd_vectors);
    task->signalfd_vectors = NULL;
    task->signalfd_vector_count = task->signalfd_read_flags = 0;
    task->signalfd_vector_bytes = 0;
    task->socket_io_deadline = 0;
    task->socket_io_timed = false;
    task->mmsg = (struct task_mmsg_state){0};
    if (file) task_file_put(file);
}

/**
 * @brief Allocate an opened descriptor and retain its inode or console terminal.
 * @param task Descriptor-table owner under the execution transaction.
 * @param node Validated backing node, borrowed during initialization.
 * @param flags Validated status and internal device flags.
 * @param path Optional NUL-terminated device or file pathname.
 * @return Descriptor number or negative errno; failed inode/write/console setup
 * releases the slot, inode and any write lease. O_PATH does not open a terminal.
 */
int alloc_task_fd(struct task_struct *task, const struct storage_node *node, uint32_t flags, const char *path)
{
    if (!task || !node) return -RELIEFOS_EINVAL;
    struct task_file *file;
    int fd = task_allocate_fd(task, 0, &file);
    if (fd < 0) {
        return fd;
    }
    int ret = storage_inode_get(node, &file->inode);
    if (ret < 0) {
        task_discard_file_fd(task,fd);
        return ret;
    }
    file->node = *node;
    file->flags = flags;
    if (flags & RELIEFOS_O_CLOEXEC) task_fd_set_descriptor_flags(task, fd, 1);
    if(file->inode && node->type==RELIEFOS_FS_TYPE_FILE &&
       !(flags&TASK_FILE_FLAG_PATH) && file_can_write(file)) {
        ret=storage_inode_write_get(file->inode);
        if(ret){task_discard_file_fd(task,fd);return ret;}
        file->inode_write_access=true;
    }
    copy_text(file->path, sizeof(file->path), path);
    return fd;
}

int task_duplicate_file_fd(struct task_struct *task, int old_fd, int minimum_fd,
                                  uint32_t fd_flags)
{
    struct task_file *source = task_file_for_fd(task, old_fd);
    if (!source) return -RELIEFOS_EBADF;
    if (minimum_fd < 0 || (uint64_t)minimum_fd >= sched_task_limits(task)->nofile.rlim_cur) return -RELIEFOS_EINVAL;
    return task_install_fd_reference(task, minimum_fd, source, fd_flags);
}

/**
 * @brief Check the retained file access mode without acquiring a reference.
 * @param file Borrowed stable OFD; NULL preserves the legacy read-only default.
 * @return One for RDONLY/RDWR, zero otherwise.
 * Execution-owned task context; no allocation, locks, user access or ownership transfer.
 */
int file_can_read(const struct task_file *file)
{
    uint32_t acc = file ? (file->flags & RELIEFOS_O_ACCMODE) : RELIEFOS_O_RDONLY;
    return acc == RELIEFOS_O_RDONLY || acc == RELIEFOS_O_RDWR;
}

/**
 * @brief Check whether the retained file access mode permits writes.
 * @param file Borrowed stable OFD, nullable.
 * @return One for WRONLY/RDWR, zero otherwise, including NULL.
 * Execution-owned task context; no allocation, locks, user access or ownership transfer.
 */
int file_can_write(const struct task_file *file)
{
    uint32_t acc = file ? (file->flags & RELIEFOS_O_ACCMODE) : RELIEFOS_O_RDONLY;
    return acc == RELIEFOS_O_WRONLY || acc == RELIEFOS_O_RDWR;
}

EXPORT_SYMBOL(file_can_read);
EXPORT_SYMBOL(file_can_write);
EXPORT_SYMBOL(task_file_get);
EXPORT_SYMBOL(task_file_put);
