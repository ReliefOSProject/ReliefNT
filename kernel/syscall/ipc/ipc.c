/*
 * ReliefOS IPC syscall support: anonymous pipes and descriptor endpoints.
 */
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/sched.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/object.h>
#include <reliefnt/heap.h>
#include <reliefnt/wait.h>
#include <reliefnt/futex.h>
#include <reliefnt/sysv_shm.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/mount.h>
#include <reliefnt/text_stream.h>
#include <reliefos/fs_abi.h>
#include <linux/errno.h>
#include <linux/stat.h>
#include <linux/statfs.h>
#ifdef CONFIG_SWAP
#include <reliefnt/swap.h>
#endif

/* Linux's default is sixteen pages. Capacity is per pipe, not a global pool. */
#define TASK_PIPE_RING_CAP (TASK_PIPE_CAP + 1u)
#define TASK_PIPE_BUF 4096u
#define TASK_PIPE_PAGE 4096u
#define TASK_PIPE_USER_MAX (1024u * 1024u)
#define TASK_PIPE_USER_SOFT_PAGES 16384u

struct pipe_user {
    struct pipe_user *next;
    uint32_t uid;
    uint32_t pipes;
    uint64_t pages;
};

static struct pipe_user *pipe_users;

struct pipe_path;

struct task_pipe {
    struct kernel_spinlock data_lock;
    uint8_t used;
    uint8_t reserved[3];
    uint32_t readers;
    uint32_t writers;
    uint32_t reader_generation, writer_generation;
    uint32_t handle;
    bool named;
    bool poll_seen;
    struct storage_node node;
    uint32_t head;
    uint32_t tail;
    uint32_t capacity;
    uint8_t *data;
    struct task_pipe *next;
    struct pipe_user *owner;
    struct pipe_path *path;
    struct kernel_wait_queue wait_read;
    struct kernel_wait_queue wait_write;
};

static struct task_pipe *task_pipes;

/** @brief Identity and metadata retained independently of live pipe endpoints. */
struct pipe_path {
    uint64_t inode;
    struct reliefos_permissions permissions;
    struct task_pipe *pipe;
};

static uint64_t next_pipe_inode = 1;
static const struct vfs_backend_ops pipe_path_ops;

/** @brief Anonymous pipe mounts have no named children. */
static int pipe_path_lookup(void *context, const struct storage_node *parent,
                            const char *name, struct storage_node *out)
{
    (void)context; (void)parent; (void)name; (void)out;
    return -ENOENT;
}

/** @brief Check the retained inode against its pipe-owned identity. */
static bool pipe_path_inode(const struct pipe_path *path, const struct storage_node *node)
{
    return path && node && node->type == RELIEFOS_FS_TYPE_FIFO &&
           node->flags == STORAGE_NODE_FLAG_PIPEFS && node->entry_id == path->inode;
}

/** @brief Retain only the private root and its single anonymous FIFO. */
static int pipe_path_retain(void *context, const struct storage_node *node, void **pin)
{
    *pin = NULL;
    if (node->type == RELIEFOS_FS_TYPE_DIR && !node->entry_id) return 0;
    if (!pipe_path_inode(context, node)) return -ENOENT;
    *pin = context;
    return 0;
}

/** @brief The mount owns the shared metadata until every path is released. */
static void pipe_path_release(void *context, const struct storage_node *node, void *pin)
{
    (void)context; (void)node; (void)pin;
}

/** @brief Compare identities within the same retained backend. */
static bool pipe_path_same(void *context, const struct storage_node *left,
                           const struct storage_node *right)
{
    (void)context;
    return left->type == right->type && left->entry_id == right->entry_id;
}

/** @brief Free metadata after the last path and endpoint have been retired. */
static void pipe_path_destroy(void *context)
{
    kernel_free(context);
}

/** @brief Read or update the anonymous inode's owner and permission bits. */
static int pipe_path_permissions(void *context, const struct vfs_path *path,
                                 struct reliefos_permissions *value, bool write)
{
    struct pipe_path *identity = context;
    if (!pipe_path_inode(identity, vfs_path_node(path))) return -ENOENT;
    if (write) {
        identity->permissions = *value;
        identity->permissions.mode &= 07777;
    } else *value = identity->permissions;
    return 0;
}

/** @brief Report stable pipefs inode and current permission metadata. */
static int pipe_path_getattr(void *context, const struct vfs_path *path,
                             struct linux_stat_abi *out)
{
    struct pipe_path *identity = context;
    if (!pipe_path_inode(identity, vfs_path_node(path))) return -ENOENT;
    *out = (struct linux_stat_abi){
        .st_dev = 205, .st_ino = identity->inode, .st_nlink = 1,
        .st_mode = LINUX_S_IFIFO | identity->permissions.mode,
        .st_uid = identity->permissions.uid, .st_gid = identity->permissions.gid,
        .st_blksize = 4096,
    };
    return 0;
}

/** @brief Report Linux pipefs type for the retained anonymous inode. */
static int pipe_path_statfs(void *context, const struct storage_node *node,
                            struct linux_statfs_abi *out)
{
    if (!pipe_path_inode(context, node)) return -ENOENT;
    *out = (struct linux_statfs_abi){.f_type = 0x50495045, .f_bsize = 4096,
        .f_frsize = 4096, .f_namelen = VFS_NAME_MAX, .f_fsid = {205, 0}};
    return 0;
}

/** @brief Render the anonymous inode as a procfs pipe link target. */
static int pipe_path_display(void *context, const struct storage_node *node,
                             char *buffer, size_t capacity)
{
    struct pipe_path *identity = context;
    if (!pipe_path_inode(identity, node)) return -ENOENT;
    char label[sizeof("pipe:[]") + 20];
    struct text_stream text = {.buffer = label, .capacity = sizeof(label)};
    text_string(&text, "pipe:[");
    text_unsigned(&text, identity->inode);
    text_string(&text, "]");
    if (text.written >= capacity) return -ENAMETOOLONG;
    __builtin_memcpy(buffer, label, text.written);
    buffer[text.written] = 0;
    return 0;
}

static const struct vfs_backend_ops pipe_path_ops = {
    .lookup = pipe_path_lookup, .retain = pipe_path_retain, .release = pipe_path_release,
    .same_node = pipe_path_same, .destroy = pipe_path_destroy,
    .permissions = pipe_path_permissions, .getattr = pipe_path_getattr,
    .statfs = pipe_path_statfs, .display_name = pipe_path_display,
};

/** @brief Create the detached VFS identity for one live anonymous pipe.
 * @param pipe Live pipe without a path, held by the caller.
 * @param task Creator whose filesystem credentials own the new inode.
 * @param out Empty output receiving one owned path.
 * @return Zero or negative errno. Failure leaves pipe and output unchanged.
 */
static int pipe_path_new(struct task_pipe *pipe, const struct task *task, struct vfs_path *out)
{
    if (!next_pipe_inode) return -EOVERFLOW;
    struct pipe_path *identity = kernel_malloc(sizeof(*identity));
    if (!identity) return -ENOMEM;
    *identity = (struct pipe_path){.inode = next_pipe_inode++,
        .permissions = {0600, task->fsuid, task->fsgid}, .pipe = pipe};
    struct storage_node root = {.type = RELIEFOS_FS_TYPE_DIR};
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_FIFO,
        .flags = STORAGE_NODE_FLAG_PIPEFS, .entry_id = identity->inode};
    struct vfs_mount *mount;
    int rc = vfs_mount_new(&pipe_path_ops, identity, NULL, &root, &mount);
    if (rc) { kernel_free(identity); return rc; }
    rc = vfs_path_anonymous(mount, &node, out);
    if (!rc) pipe->path = identity;
    vfs_mount_put(mount);
    return rc;
}

/** @brief Check Linux pipe resource-limit privilege in the current credentials.
 * @return True for CAP_SYS_RESOURCE or CAP_SYS_ADMIN, false without a current task.
 * Only the initial user namespace may override the shared pipe quota.
 */
static bool task_pipe_privileged(void)
{
    const struct task *task = sched_current_task();
    return task && (task_initial_capabilities(task) & ((1ULL << CAP_SYS_RESOURCE) | (1ULL << CAP_SYS_ADMIN)));
}

/** @brief Allocate a stable pipe object, ring and per-UID accounting entry.
 * @param node Optional FIFO identity, NULL for an anonymous pipe.
 * @param error Negative error output on failure; must be writable.
 * @return Published object under execution ownership, or NULL with no resources retained.
 */
static struct task_pipe *task_pipe_create(const struct storage_node *node, int *error)
{
    const struct task *task = sched_current_task();
    uint32_t uid = task ? task->uid : 0;
    struct pipe_user *owner = pipe_users;
    while (owner && owner->uid != uid) owner = owner->next;
    bool new_owner = !owner;
    if (new_owner) {
        owner = kernel_malloc(sizeof(*owner));
        if (!owner) { *error = -RELIEFOS_ENOMEM; return NULL; }
        *owner = (struct pipe_user){.uid = uid};
    }
    uint32_t capacity = !task_pipe_privileged() && owner->pages >= TASK_PIPE_USER_SOFT_PAGES
                            ? 2u * TASK_PIPE_PAGE : TASK_PIPE_CAP;
    struct task_pipe *pipe = kernel_malloc_accounted(sizeof(*pipe));
    if (!pipe) { if (new_owner) kernel_free(owner); *error = -RELIEFOS_ENOMEM; return NULL; }
    *pipe = (struct task_pipe){.used = 1, .capacity = capacity, .owner = owner};
    pipe->data = kernel_malloc_accounted((size_t)capacity + 1u);
    if (!pipe->data) {
        kernel_free(pipe); if (new_owner) kernel_free(owner);
        *error = -RELIEFOS_ENOMEM; return NULL;
    }
    kernel_wait_queue_init(&pipe->wait_read);
    kernel_wait_queue_init(&pipe->wait_write);
    pipe->handle = kernel_object_insert(kernel_objects(), pipe, KERNEL_OBJECT_PIPE);
    if (!pipe->handle) {
        kernel_free(pipe->data); kernel_free(pipe); if (new_owner) kernel_free(owner);
        *error = -RELIEFOS_ENFILE; return NULL;
    }
    if (node) { pipe->named = true; pipe->node = *node; }
    if (new_owner) { owner->next = pipe_users; pipe_users = owner; }
    ++owner->pipes;
    owner->pages += capacity / TASK_PIPE_PAGE;
    pipe->next = task_pipes;
    task_pipes = pipe;
    return pipe;
}

/** @brief Unlink and free an unreferenced pipe and its ring under execution ownership.
 * @param pipe Live object with no read or write endpoint references.
 */
static void task_pipe_destroy(struct task_pipe *pipe)
{
    if (pipe->path) pipe->path->pipe = NULL;
    struct task_pipe **link = &task_pipes;
    while (*link && *link != pipe) link = &(*link)->next;
    if (*link) *link = pipe->next;
    (void)kernel_object_remove(kernel_objects(), pipe->handle, KERNEL_OBJECT_PIPE, NULL);
    if (pipe->owner) {
        struct pipe_user *owner = pipe->owner;
        owner->pages -= pipe->capacity / TASK_PIPE_PAGE;
        if (!--owner->pipes) {
            struct pipe_user **user = &pipe_users;
            while (*user && *user != owner) user = &(*user)->next;
            if (*user) *user = owner->next;
            kernel_free(owner);
        }
    }
    kernel_free(pipe->data);
    kernel_free(pipe);
}

static struct task_pipe *task_pipe_for_file(const struct task_file *file)
{
    if (!file || !(file->flags & TASK_FILE_FLAG_PIPE)) {
        return NULL;
    }
    return (struct task_pipe *)kernel_object_lookup(kernel_objects(), file->aux,
                                                    KERNEL_OBJECT_PIPE);
}

/** @brief Count buffered bytes from the pipe's bounded ring cursors.
 * @param pipe Live pipe under exclusive execution ownership or its data lock.
 * @return Current byte count. The ring has one spare byte to distinguish full
 * from empty, and each cursor is strictly below capacity plus one.
 */
static uint32_t pipe_buffered(const struct task_pipe *pipe)
{
    uint32_t head = pipe->head, tail = pipe->tail;
    return head >= tail ? head - tail : pipe->capacity + 1u - tail + head;
}

/** @brief Apply Linux pipe sizing while retaining byte order and per-UID accounting.
 * @param file Pinned pipe open-file description under execution ownership.
 * @param setting True to set capacity, false to query it.
 * @param bytes Requested unsigned int capacity; zero rounds up to one page.
 * @return Capacity or negative EBADF, EINVAL, EPERM, EBUSY, or ENOMEM. On
 * failure the ring, buffered bytes and accounting remain unchanged.
 */
int64_t task_pipe_capacity(struct task_file *file, bool setting, uint32_t bytes)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe) return -RELIEFOS_EBADF;
    if (!setting) return pipe->capacity;
    if (bytes > (1u << 30)) return -RELIEFOS_EINVAL;
    uint32_t capacity = TASK_PIPE_PAGE;
    while (capacity < bytes) capacity <<= 1;
    if (!task_pipe_privileged() && capacity > TASK_PIPE_USER_MAX) return -RELIEFOS_EPERM;
    uint32_t used = pipe_buffered(pipe);
    if (used > capacity) return -RELIEFOS_EBUSY;
    if (capacity == pipe->capacity) return capacity;
    if (capacity > pipe->capacity && pipe->owner && !task_pipe_privileged() &&
        pipe->owner->pages + (capacity - pipe->capacity) / TASK_PIPE_PAGE > TASK_PIPE_USER_SOFT_PAGES)
        return -RELIEFOS_EPERM;
    uint8_t *data = kernel_malloc_accounted((size_t)capacity + 1u);
    if (!data) return -RELIEFOS_ENOMEM;
    uint32_t first = pipe->capacity + 1u - pipe->tail;
    if (first > used) first = used;
    __builtin_memcpy(data, pipe->data + pipe->tail, first);
    if (used > first) __builtin_memcpy(data + first, pipe->data, used - first);
    uint8_t *old = pipe->data;
    if (pipe->owner)
        pipe->owner->pages = pipe->owner->pages - pipe->capacity / TASK_PIPE_PAGE + capacity / TASK_PIPE_PAGE;
    pipe->data = data;
    pipe->capacity = capacity;
    pipe->tail = 0;
    pipe->head = used;
    kernel_free(old);
    (void)kernel_wait_queue_wake_all(&pipe->wait_write);
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLOUT);
    return capacity;
}

/**
 * @brief Acquire read/write endpoint counts for a newly owned description.
 * @param file Pipe description under the kernel execution lock.
 */
void task_pipe_retain(struct task_file *file)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe) return;
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_RDONLY) {
        ++pipe->writers;
        ++pipe->writer_generation;
    }
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_WRONLY) {
        ++pipe->readers;
        ++pipe->reader_generation;
    }
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, 0);
}

/**
 * @brief Release endpoint counts, wake peers and reclaim the final pipe object.
 * @param file Owned pipe description under the kernel execution lock.
 */
void task_pipe_release(struct task_file *file)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe) return;
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_RDONLY) {
        if (pipe->writers) --pipe->writers;
        if (!pipe->writers) (void)kernel_wait_queue_wake_all(&pipe->wait_read);
    }
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_WRONLY && pipe->readers) {
        --pipe->readers;
        if (!pipe->readers) (void)kernel_wait_queue_wake_all(&pipe->wait_write);
    }
    if (!pipe->readers && !pipe->writers) {
        (void)kernel_wait_queue_wake_all(&pipe->wait_read);
        (void)kernel_wait_queue_wake_all(&pipe->wait_write);
        task_pipe_destroy(pipe);
        kernel_poll_readiness_notify();
    } else {
        uint32_t events = !pipe->readers ? POLLERR : !pipe->writers ? POLLHUP : 0;
        if (events)
            kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, events);
        else kernel_poll_readiness_notify();
    }
}

/** @brief Allocate one descriptor and retain its pipe endpoint on success.
 * @param task Owning task under execution ownership.
 * @param pipe_handle Live generation-checked pipe handle.
 * @param flags Linux access and status flags for the new endpoint.
 * @param path Borrowed retained anonymous pipe inode.
 * @return New descriptor or negative EINVAL/descriptor-allocation error.
 */
static int alloc_task_pipe_fd(struct task *task, uint32_t pipe_handle, uint32_t flags,
                              const struct vfs_path *path)
{
    if (!task || !kernel_object_lookup(kernel_objects(), pipe_handle, KERNEL_OBJECT_PIPE))
        return -RELIEFOS_EINVAL;
    struct task_file *file;
    int fd = task_allocate_fd(task, 0, &file);
    if (fd < 0) return fd;
    file->flags = TASK_FILE_FLAG_PIPE | flags;
    if ((flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_RDONLY)
        file->flags |= TASK_FILE_FLAG_PIPE_WRITE;
    file->fd_flags = (flags & RELIEFOS_O_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0;
    file->aux = pipe_handle;
    file->node = *vfs_path_node(path);
    vfs_path_get(path, &file->path_ref);
    task_pipe_retain(file);
    return fd;
}

/** @copydoc task_pipe_open */
int task_pipe_open(struct task *task, const struct vfs_path *path, uint32_t flags)
{
    if (!task) return -RELIEFOS_ESRCH;
    if ((flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_ACCMODE) return -RELIEFOS_EINVAL;
    struct pipe_path *identity = vfs_path_backend_context(path, &pipe_path_ops);
    if (!pipe_path_inode(identity, vfs_path_node(path))) return -ENXIO;

    struct task_pipe *pipe = identity->pipe;
    bool created = false;
    if (!pipe) {
        int error = 0;
        pipe = task_pipe_create(NULL, &error);
        if (!pipe) return error;
        identity->pipe = pipe;
        pipe->path = identity;
        created = true;
    }
    int fd = alloc_task_pipe_fd(task, pipe->handle, flags, path);
    if (fd < 0 && created) task_pipe_destroy(pipe);
    return fd;
}

/** @brief Snapshot unread pipe bytes without consuming data or waiting.
 * @param file Borrowed read or write endpoint, pinned by execution ownership.
 * @return Buffered byte count or -EBADF for a stale/nonpipe description.
 * The data lock excludes parallel resident transfers; no usercopy occurs here.
 */
int task_pipe_available(const struct task_file *file)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe) return -RELIEFOS_EBADF;
    uint64_t flags;
    kernel_spin_lock_irqsave(&pipe->data_lock, &flags);
    uint32_t count = pipe_buffered(pipe);
    kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
    return (int)count;
}

/** @brief Copy buffered bytes while serializing this pipe's ring only.
 * @param pipe Live data-locked pipe. @param buffer Prepared writable memory.
 * @param count Committed byte count, no larger than the buffered data.
 * Caller prevents page faults while holding data_lock; no wait or allocation.
 */
static void pipe_copy_read(struct task_pipe *pipe, void *buffer, uint32_t count)
{
    if (!count) return;
    uint32_t to_end = pipe->capacity + 1u - pipe->tail;
    uint32_t first = count < to_end ? count : to_end;
    __builtin_memcpy(buffer, pipe->data + pipe->tail, first);
    if (count > first) __builtin_memcpy((uint8_t *)buffer + first, pipe->data, count - first);
    pipe->tail = count < to_end ? pipe->tail + count : count - to_end;
}

/** @brief Copy a bounded accepted write while holding one pipe's data lock.
 * @param pipe Live data-locked pipe. @param buffer Prepared readable bytes.
 * @param count Accepted bytes, no larger than the available space.
 * Caller prevents page faults and keeps the entire atomic record locked.
 */
static void pipe_copy_write(struct task_pipe *pipe, const void *buffer, uint32_t count)
{
    if (!count) return;
    uint32_t to_end = pipe->capacity + 1u - pipe->head;
    uint32_t first = count < to_end ? count : to_end;
    __builtin_memcpy(pipe->data + pipe->head, buffer, first);
    if (count > first) __builtin_memcpy(pipe->data, (const uint8_t *)buffer + first, count - first);
    pipe->head = count < to_end ? pipe->head + count : count - to_end;
}

/** @brief Complete a ready anonymous-pipe transfer under shared execution ownership.
 * @param file Borrowed stable OFD; the execution gate excludes close/resize.
 * @param buffer Resident user bytes, writable for a read operation.
 * @param length Bounded transfer count, already fully checked without faults.
 * @param writing True to write into the pipe, false to consume it.
 * @param result Required completion output, untouched on fallback.
 * @return True after an ordinary completion; false without changing the pipe
 * when a waiter, signal, invalid endpoint or named inode needs the full path.
 * Lock order is execution gate -> data_lock. Queue/scheduler locks are acquired
 * only after releasing data_lock; gate ownership pins the pipe and waiters.
 * Endpoint counts and buffer replacement remain exclusive-gate operations.
 */
bool task_pipe_try_io(struct task_file *file, void *buffer, uint32_t length,
                       bool writing, int *result)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->named || !result || (file->flags & TASK_FILE_FLAG_PATH) ||
        (writing ? (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_RDONLY :
                   (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_WRONLY)) return false;
    if (!length) { *result = 0; return true; }
    uint64_t flags;
    kernel_spin_lock_irqsave(&pipe->data_lock, &flags);
    uint32_t used = pipe_buffered(pipe), available = pipe->capacity - used;
    uint32_t minimum = (file->flags & RELIEFOS_O_NONBLOCK) && length > TASK_PIPE_BUF ? 1u : length;
    if (writing ? (!pipe->readers || !available ||
                    (length <= pipe->capacity && available < minimum)) : (!used && pipe->writers)) {
        kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
        return false;
    }
    uint32_t limit = writing ? available : used;
    uint32_t count = length < limit ? length : limit;
    if (writing) pipe_copy_write(pipe, buffer, count);
    else pipe_copy_read(pipe, buffer, count);
    kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
    if (count) {
        if (writing) {
            (void)kernel_wait_queue_wake_all(&pipe->wait_read);
            if (pipe->poll_seen)
                kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLIN);
        } else {
            (void)kernel_wait_queue_wake_satisfied(&pipe->wait_write, available + count);
            if (pipe->poll_seen && used == pipe->capacity)
                kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLOUT);
        }
    }
    *result = (int)count;
    return true;
}

/** @brief Read available pipe bytes, distinguishing EOF and a waiting writer.
 * @param file Pinned description under exclusive execution ownership.
 * @param buffer Prepared writable destination for length bytes.
 * @param length Maximum byte count. @return Bytes, EOF or EBADF/EAGAIN.
 * The data lock covers the copy only. Exclusive gate ownership serializes
 * condition checks with wait registration, preventing check-to-sleep races.
 */
int task_pipe_read(struct task_file *file, void *buffer, uint32_t length)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_WRONLY) return -RELIEFOS_EBADF;
    if (!length) return 0;
    kernel_wait_queue_remove(&pipe->wait_read, sched_current_task());
    uint64_t flags;
    kernel_spin_lock_irqsave(&pipe->data_lock, &flags);
    uint32_t used = pipe_buffered(pipe);
    uint32_t count = length < used ? length : used;
    pipe_copy_read(pipe, buffer, count);
    kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
    if (count) {
        (void)kernel_wait_queue_wake_satisfied(&pipe->wait_write, pipe->capacity - used + count);
        if (pipe->poll_seen && used == pipe->capacity)
            kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLOUT);
        return (int)count;
    }
    if (!pipe->writers) return 0;
    if (file->flags & RELIEFOS_O_NONBLOCK) return -RELIEFOS_EAGAIN;
    kernel_wait_queue_block_current(&pipe->wait_read);
    return -RELIEFOS_EAGAIN;
}

/** @brief Write atomically up to PIPE_BUF and signal a missing reader.
 * @param file Pinned description under exclusive execution ownership.
 * @param buffer Prepared readable source for length bytes.
 * @param length Requested bytes. @return Bytes or EBADF/EPIPE/EAGAIN.
 * The data lock covers admission and the complete copy. No scheduler or
 * wait-queue lock is nested inside it; exclusive gate ownership makes sleep
 * registration atomic relative to every parallel data transaction.
 */
int task_pipe_write(struct task_file *file, const void *buffer, uint32_t length)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_RDONLY) return -RELIEFOS_EBADF;
    if (!length) return 0;
    if (!pipe->readers) {
        (void)sched_signal_user_task(sched_current_pid(), 13);
        return -RELIEFOS_EPIPE;
    }
    kernel_wait_queue_remove(&pipe->wait_write, sched_current_task());
    uint64_t flags;
    kernel_spin_lock_irqsave(&pipe->data_lock, &flags);
    uint32_t available = pipe->capacity - pipe_buffered(pipe);
    uint32_t minimum = (file->flags & RELIEFOS_O_NONBLOCK) && length > TASK_PIPE_BUF ? 1u : length;
    if (length <= pipe->capacity && available < minimum) {
        kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
        if (file->flags & RELIEFOS_O_NONBLOCK) return -RELIEFOS_EAGAIN;
        kernel_wait_queue_block_current_minimum(&pipe->wait_write, length);
        return -RELIEFOS_EAGAIN;
    }
    uint32_t count = length < available ? length : available;
    pipe_copy_write(pipe, buffer, count);
    kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
    if (count) {
        (void)kernel_wait_queue_wake_all(&pipe->wait_read);
        if (pipe->poll_seen)
            kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLIN);
        return (int)count;
    }
    if (file->flags & RELIEFOS_O_NONBLOCK) return -RELIEFOS_EAGAIN;
    kernel_wait_queue_block_current_minimum(&pipe->wait_write, 1);
    return -RELIEFOS_EAGAIN;
}

/**
 * @brief Report readiness and mark this pipe for subsequent data notifications.
 * @param file Pinned description under the exclusive execution gate.
 * @param events Requested poll events.
 * @return Ready bits and unconditional HUP/ERR/NVAL notifications.
 */
short task_pipe_poll(const struct task_file *file, short events)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    short result = 0;
    if (!pipe) {
        return POLLNVAL;
    }
    /* Every poll/epoll scan reaches here before sleeping. The execution gate
     * orders this first scan against data transfers on the same pipe. */
    pipe->poll_seen = true;
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_RDONLY) {
        if (pipe->readers == 0) {
            result |= POLLERR;
        } else if ((events & POLLOUT) && pipe_buffered(pipe) < pipe->capacity) {
            result |= POLLOUT;
        }
    }
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_WRONLY) {
        if (pipe->tail != pipe->head) result |= events & POLLIN;
        if (pipe->writers == 0 && (!pipe->named || file->aux2 != pipe->writer_generation)) {
            result |= POLLHUP;
        }
    }
    return result;
}

/**
 * @brief Open or resume a FIFO using Linux partner-generation rendezvous.
 * @param task Current task with the execution lock held.
 * @param node FIFO identity, NULL only on retry of an existing open.
 * @param flags Linux open flags; O_PATH must be handled by the caller.
 * @param path Canonical path for descriptor diagnostics.
 * @return Published descriptor, negative errno, or KERNEL_SYSCALL_BLOCKED while waiting for a partner.
 */
int task_fifo_open(struct task *task, const struct storage_node *node,
                   uint32_t flags, const char *path)
{
    if (!task) return -RELIEFOS_ESRCH;
    struct task_file *file = task->fifo_open_file;
    struct task_pipe *pipe = file ? task_pipe_for_file(file) : NULL;
    if (!file) {
        if (!node) return -RELIEFOS_EINVAL;
        for (struct task_pipe *candidate = task_pipes; candidate; candidate = candidate->next) {
            if (candidate->named && candidate->node.volume_id == node->volume_id &&
                candidate->node.first_cluster == node->first_cluster && candidate->node.flags == node->flags) {
                pipe = candidate;
                break;
            }
        }
        uint32_t access = flags & RELIEFOS_O_ACCMODE;
        if (access == RELIEFOS_O_ACCMODE) return -RELIEFOS_EINVAL;
        if (access == RELIEFOS_O_WRONLY && (flags & RELIEFOS_O_NONBLOCK) && (!pipe || !pipe->readers))
            return -6; /* Linux ENXIO, without publishing any endpoint. */
        file = kernel_malloc(sizeof(*file));
        if (!file) return -RELIEFOS_ENOMEM;
        *file = (struct task_file){.used = 1, .node = *node, .flags = flags | TASK_FILE_FLAG_PIPE,
            .fd_flags = (flags & RELIEFOS_O_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0};
        if (access != RELIEFOS_O_RDONLY) file->flags |= TASK_FILE_FLAG_PIPE_WRITE;
        int ret = storage_inode_get(node, &file->inode);
        if (ret < 0) { kernel_free(file); return ret; }
        if (!pipe) {
            pipe = task_pipe_create(node, &ret);
            if (!pipe) { (void)storage_inode_put(file->inode); kernel_free(file); return ret; }
        }
        file->aux = pipe->handle;
        /* A nonblocking reader suppresses HUP until a writer has existed. */
        file->aux2 = access == RELIEFOS_O_WRONLY ? pipe->reader_generation : pipe->writer_generation;
        if (access == RELIEFOS_O_RDONLY && pipe->writers) file->aux2 = pipe->writer_generation - 1u;
        if (path) {
            uint32_t i = 0;
            for (; path[i] && i + 1 < sizeof(file->path); ++i) file->path[i] = path[i];
            file->path[i] = 0;
        }
        task_pipe_retain(file);
        file->proc_counted = true;
        proc_account_file(1);
        task->fifo_open_file = file;
        (void)kernel_wait_queue_wake_all(&pipe->wait_read);
    }
    uint32_t access = file->flags & RELIEFOS_O_ACCMODE;
    if (!(file->flags & RELIEFOS_O_NONBLOCK) &&
        ((access == RELIEFOS_O_RDONLY && !pipe->writers && file->aux2 == pipe->writer_generation) ||
         (access == RELIEFOS_O_WRONLY && !pipe->readers && file->aux2 == pipe->reader_generation))) {
        /* This is a pipe rendezvous, not pending disk I/O. The blocked
         * sentinel releases the storage transaction before scheduling. */
        kernel_wait_queue_block_current(&pipe->wait_read);
        return KERNEL_SYSCALL_BLOCKED;
    }
    kernel_wait_queue_remove(&pipe->wait_read, task);
    struct task_file *destination;
    int fd = task_allocate_fd(task, 0, &destination);
    if (fd < 0) { task_fifo_cancel(task); return fd; }
    if (destination->proc_counted)
        proc_account_file(-1);
    *destination = *file;
    task->fifo_open_file = NULL;
    kernel_free(file);
    return fd;
}

/**
 * @brief Create two descriptors for a resource-backed anonymous pipe.
 * @param user_ptr Validated user array for two int descriptors.
 * @return Zero, negative descriptor/allocation error, or EFAULT; publishes
 * neither endpoint on failure. Caller holds execution ownership.
 */
/** @brief Prepare the two descriptor outputs before publishing either end.
 * @param task Live calling task. @param pointer Two-int user output.
 * @return Zero, EFAULT or the private prerequisite-wait marker. No descriptor
 * or pipe is created until the complete bounded output is writable.
 */
static int ipc_prepare_pipe_output(struct task *task,uint64_t pointer)
{
    if(!task)return -RELIEFOS_EFAULT;
#ifdef CONFIG_SWAP
    int ret=swap_prepare_user_range(task,pointer,sizeof(int)*2u,true);
    if(ret==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
    if(ret<0)return -RELIEFOS_EFAULT;
#endif
    return user_range_writable(pointer,sizeof(int)*2u) ? 0 : -RELIEFOS_EFAULT;
}

int syscall_ipc_pipe(uint64_t user_ptr)
{
    struct task *task = sched_current_task();
    int prep=ipc_prepare_pipe_output(task,user_ptr);if(prep)return prep;
    int error = 0;
    struct task_pipe *pipe = task_pipe_create(NULL, &error);
    if (!pipe) return error;
    struct vfs_path path = {0};
    error = pipe_path_new(pipe, task, &path);
    if (error) { task_pipe_destroy(pipe); return error; }
    int read_fd = alloc_task_pipe_fd(task, pipe->handle, RELIEFOS_O_RDONLY, &path);
    if (read_fd < 0) {
        task_pipe_destroy(pipe);
        vfs_path_put(&path);
        return read_fd;
    }
    int write_fd = alloc_task_pipe_fd(task, pipe->handle, RELIEFOS_O_WRONLY, &path);
    if (write_fd < 0) {
        /* Releasing the single endpoint also destroys the pipe. */
        task_discard_file_fd(task, read_fd);
        vfs_path_put(&path);
        return write_fd;
    }
    vfs_path_put(&path);
    ((int *)(uintptr_t)user_ptr)[0] = read_fd;
    ((int *)(uintptr_t)user_ptr)[1] = write_fd;
    return 0;
}

int syscall_ipc_pipe2(uint64_t user_ptr, uint64_t flags)
{
    flags = (uint32_t)flags;
    struct task *task = sched_current_task();
    int fds[2];
    struct task_file *read_file;
    struct task_file *write_file;
    if (flags & ~(uint32_t)(RELIEFOS_O_NONBLOCK | RELIEFOS_O_CLOEXEC)) {
        return -RELIEFOS_EINVAL;
    }
    int prep=ipc_prepare_pipe_output(task,user_ptr);if(prep)return prep;
    int result = syscall_ipc_pipe(user_ptr);
    if (result < 0 || !task) return result;
    fds[0] = ((const int *)(uintptr_t)user_ptr)[0];
    fds[1] = ((const int *)(uintptr_t)user_ptr)[1];
    read_file = task_file_for_fd(task, fds[0]);
    write_file = task_file_for_fd(task, fds[1]);
    if (!read_file || !write_file) return -RELIEFOS_EBADF;
    if (flags & RELIEFOS_O_NONBLOCK) {
        read_file->flags |= RELIEFOS_O_NONBLOCK;
        write_file->flags |= RELIEFOS_O_NONBLOCK;
    }
    if (flags & RELIEFOS_O_CLOEXEC) {
        read_file->fd_flags |= RELIEFOS_FD_CLOEXEC;
        write_file->fd_flags |= RELIEFOS_FD_CLOEXEC;
    }
    return 0;
}

int syscall_ipc_owns(uint64_t number)
{
    switch (number) {
    case __NR_shmget:
    case __NR_shmat:
    case __NR_shmdt:
    case __NR_shmctl:
        return 1;
    case LINUX_SYS_MSGGET:
    case LINUX_SYS_SEMGET:
    case LINUX_SYS_SEMOP:
    case LINUX_SYS_SEMCTL:
    case LINUX_SYS_SEMTIMEDOP:
    case LINUX_SYS_MSGSND:
    case LINUX_SYS_MSGRCV:
    case LINUX_SYS_MSGCTL:
    case LINUX_SYS_PIPE:
    case LINUX_SYS_PIPE2:
    case LINUX_SYS_DUP:
    case LINUX_SYS_DUP2:
    case LINUX_SYS_FORK:
    case LINUX_SYS_VFORK:
    case LINUX_SYS_EXECVE:
    case LINUX_SYS_EXIT:
    case LINUX_SYS_WAIT4:
        return 1;
    default:
        return 0;
    }
}

int64_t syscall_ipc_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
                             uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    if (number == __NR_shmget || number == __NR_shmat ||
        number == __NR_shmdt || number == __NR_shmctl)
        return syscall_sysv_shm(number, a0, a1, a2);
    if (number == LINUX_SYS_PIPE2) return syscall_ipc_pipe2(a0, a1);
    if ((number >= LINUX_SYS_SEMGET && number <= LINUX_SYS_SEMCTL) || number == LINUX_SYS_SEMTIMEDOP)
        return syscall_sysv_sem(number, a0, a1, a2, a3);
    if (number >= LINUX_SYS_MSGGET && number <= LINUX_SYS_MSGCTL)
        return syscall_sysv_msg(number, a0, a1, a2, a3, a4);
    return syscall_dispatch_regs_legacy(number, a0, a1, a2, a3, a4, a5);
}

/** @brief Snapshot enforced per-pipe and per-UID page policy.
 * @param index Zero=max bytes, one=soft pages, two=hard pages (no hard limit).
 * @return Configured scalar; execution-owned, no allocations or mutations.
 */
uint64_t proc_pipe_policy(unsigned index)
{
    return index == 0 ? TASK_PIPE_USER_MAX : index == 1 ? TASK_PIPE_USER_SOFT_PAGES : 0;
}
