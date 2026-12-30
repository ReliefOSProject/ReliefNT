/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <linux/sysctl.h>
#include <linux/init.h>
#include <linux/capability.h>
#include <linux/file.h>
#include <linux/cred.h>
#include <linux/splice.h>
#include <linux/fcntl.h>
#include <linux/uaccess.h>
#include <linux/termios.h>
#include "internal.h"
#include <linux/uio.h>
#include <linux/gfp.h>
#include <linux/poll.h>
#include <linux/export.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/sched.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/object.h>
#include <reliefnt/heap.h>
#include <reliefnt/pipe.h>
#include <reliefnt/paging.h>
#include <reliefnt/mm.h>
#include <reliefnt/wait.h>
#include <linux/futex.h>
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
#define TASK_PIPE_BUF 4096u
#define TASK_PIPE_PAGE 4096u
static unsigned int pipe_max_size = 1024 * 1024;
static unsigned long pipe_user_pages_soft = 16384;
static unsigned long pipe_user_pages_hard;

/** @copydoc round_pipe_size */
unsigned int round_pipe_size(unsigned int size)
{
    if (size > (1U << 31)) return 0;
    unsigned int rounded = PAGE_SIZE;
    while (rounded < size) rounded <<= 1;
    return rounded;
}

static bool too_many_pipe_buffers_soft(unsigned long pages)
{
    unsigned long soft = READ_ONCE(pipe_user_pages_soft);
    return soft && pages > soft;
}

static bool too_many_pipe_buffers_hard(unsigned long pages)
{
    unsigned long hard = READ_ONCE(pipe_user_pages_hard);
    return hard && pages > hard;
}

struct pipe_user {
    struct pipe_user *next;
    uint32_t uid;
    uint32_t pipes;
    uint64_t pages;
};

static struct pipe_user *pipe_users;

struct pipe_path;

struct pipe_user_page {
    struct page page;
    struct paging_writable_alias pin;
};

struct pipe_context {
    struct pipe_inode_info info;
    raw_spinlock_t data_lock;
    uint32_t handle;
    bool named;
    struct storage_node node;
    struct inode inode;
    uint32_t read_owner, write_owner;
    struct pipe_context *next;
    struct pipe_user *owner;
    struct pipe_path *path;
    struct kernel_wait_queue wait_read;
    struct kernel_wait_queue wait_write;
};

static struct pipe_context *task_pipes;

/** @brief Identity and metadata retained independently of live pipe endpoints. */
struct pipe_path {
    uint64_t inode;
    struct reliefos_permissions permissions;
    struct pipe_context *pipe;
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
static int pipe_path_permissions(void *context, const struct path *path,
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
static int pipe_path_getattr(void *context, const struct path *path,
                             struct kstat *out)
{
    struct pipe_path *identity = context;
    if (!pipe_path_inode(identity, vfs_path_node(path))) return -ENOENT;
    *out = (struct kstat){
        .dev = 205, .ino = identity->inode, .nlink = 1,
        .mode = S_IFIFO | identity->permissions.mode,
        .uid.val = identity->permissions.uid, .gid.val = identity->permissions.gid,
        .blksize = 4096,
    };
    return 0;
}

/** @brief Report Linux pipefs type for the retained anonymous inode. */
static int pipe_path_statfs(void *context, const struct storage_node *node,
                            struct kstatfs *out)
{
    if (!pipe_path_inode(context, node)) return -ENOENT;
    *out = (struct kstatfs){.f_type = 0x50495045, .f_bsize = 4096,
        .f_frsize = 4096, .f_namelen = VFS_NAME_MAX, .f_fsid.val = {205, 0}};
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
static int pipe_path_new(struct pipe_context *pipe, const struct task_struct *task, struct path *out)
{
    if (!next_pipe_inode) return -EOVERFLOW;
    struct pipe_path *identity = kernel_malloc(sizeof(*identity));
    if (!identity) return -ENOMEM;
    *identity = (struct pipe_path){.inode = next_pipe_inode++,
        .permissions = {0600, task->fsuid, task->fsgid}, .pipe = pipe};
    struct storage_node root = {.type = RELIEFOS_FS_TYPE_DIR};
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_FIFO,
        .flags = STORAGE_NODE_FLAG_PIPEFS, .entry_id = identity->inode};
    struct mount *mount;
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
    const struct task_struct *task = sched_current_task();
    return task && (task_initial_capabilities(task) & ((1ULL << CAP_SYS_RESOURCE) | (1ULL << CAP_SYS_ADMIN)));
}

bool generic_pipe_buf_get(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    (void)pipe;
    return get_page_unless_zero(buf->page);
}
EXPORT_SYMBOL(generic_pipe_buf_get);

void generic_pipe_buf_release(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    (void)pipe;
    put_page(buf->page);
}
EXPORT_SYMBOL(generic_pipe_buf_release);

const struct pipe_buf_operations nosteal_pipe_buf_ops = {
    .get = generic_pipe_buf_get,
    .release = generic_pipe_buf_release,
};
EXPORT_SYMBOL(nosteal_pipe_buf_ops);

static void anon_pipe_buf_release(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    if (!pipe->tmp_page && page_count(buf->page) == 1)
        pipe->tmp_page = buf->page;
    else
        put_page(buf->page);
}

static const struct pipe_buf_operations anon_pipe_buf_ops = {
    .get = generic_pipe_buf_get,
    .release = anon_pipe_buf_release,
};

/** @brief Allocate the pipe ring and account its limit without preallocating data pages.
 * @param node Optional FIFO identity, NULL for an anonymous pipe.
 * @param error Negative error output on failure; must be writable.
 * @return Published object under execution ownership, or NULL with no resources retained.
 */
static struct pipe_context *task_pipe_create(const struct storage_node *node, int *error)
{
    const struct task_struct *task = sched_current_task();
    uint32_t uid = task ? task->uid : 0;
    struct pipe_user *owner = pipe_users;
    while (owner && owner->uid != uid) owner = owner->next;
    bool new_owner = !owner;
    if (new_owner) {
        owner = kernel_malloc(sizeof(*owner));
        if (!owner) { *error = -RELIEFOS_ENOMEM; return NULL; }
        *owner = (struct pipe_user){.uid = uid};
    }
    uint32_t capacity = PIPE_DEF_BUFFERS * PAGE_SIZE;
    unsigned int max_size = READ_ONCE(pipe_max_size);
    if (capacity > max_size && !capable(CAP_SYS_RESOURCE)) capacity = max_size;
    if (!task_pipe_privileged()) {
        if (too_many_pipe_buffers_soft(owner->pages + capacity / PAGE_SIZE))
            capacity = PIPE_MIN_DEF_BUFFERS * PAGE_SIZE;
        if (too_many_pipe_buffers_hard(owner->pages + capacity / PAGE_SIZE)) {
            if (new_owner) kernel_free(owner);
            *error = -ENFILE;
            return NULL;
        }
    }
    struct pipe_context *pipe = kernel_malloc_accounted(sizeof(*pipe));
    if (!pipe) { if (new_owner) kernel_free(owner); *error = -RELIEFOS_ENOMEM; return NULL; }
    *pipe = (struct pipe_context){.owner = owner};
    pipe->info.max_usage = pipe->info.ring_size = pipe->info.nr_accounted = capacity / TASK_PIPE_PAGE;
    pipe->inode.i_mode = S_IFIFO | 0600;
    pipe->inode.i_pipe = &pipe->info;
    mutex_init(&pipe->info.mutex);
    init_waitqueue_head(&pipe->info.rd_wait);
    init_waitqueue_head(&pipe->info.wr_wait);
    pipe->info.bufs = kernel_malloc_accounted(capacity / TASK_PIPE_PAGE * sizeof(*pipe->info.bufs));
    if (!pipe->info.bufs) {
        kernel_free(pipe); if (new_owner) kernel_free(owner);
        *error = -RELIEFOS_ENOMEM; return NULL;
    }
    kernel_wait_queue_init(&pipe->wait_read);
    kernel_wait_queue_init(&pipe->wait_write);
    pipe->handle = kernel_object_insert(kernel_objects(), pipe, KERNEL_OBJECT_PIPE);
    if (!pipe->handle) {
        kernel_free(pipe->info.bufs);
        kernel_free(pipe); if (new_owner) kernel_free(owner);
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

/** @brief Unlink an unreferenced pipe and release its pages under execution ownership.
 * @param pipe Live object with no read or write endpoint references.
 */
static void task_pipe_destroy(struct pipe_context *pipe)
{
    if (pipe->path) pipe->path->pipe = NULL;
    struct pipe_context **link = &task_pipes;
    while (*link && *link != pipe) link = &(*link)->next;
    if (*link) *link = pipe->next;
    (void)kernel_object_remove(kernel_objects(), pipe->handle, KERNEL_OBJECT_PIPE, NULL);
    if (pipe->owner) {
        struct pipe_user *owner = pipe->owner;
        owner->pages -= pipe->info.ring_size;
        if (!--owner->pipes) {
            struct pipe_user **user = &pipe_users;
            while (*user && *user != owner) user = &(*user)->next;
            if (*user) *user = owner->next;
            kernel_free(owner);
        }
    }
    for (uint32_t i = pipe->info.tail; i != pipe->info.head; ++i)
        pipe_buf_release(&pipe->info, &pipe->info.bufs[i & (pipe->info.ring_size - 1u)]);
    if (pipe->info.tmp_page) put_page(pipe->info.tmp_page);
    kernel_free(pipe->info.bufs);
    kernel_free(pipe);
}

/** @brief Resolve an endpoint's generation-checked pipe handle.
 * @param file Borrowed endpoint. @return Live pipe or NULL under execution ownership.
 */
static struct pipe_context *task_pipe_for_file(const struct task_file *file)
{
    if (!file || !(file->flags & TASK_FILE_FLAG_PIPE)) {
        return NULL;
    }
    if (file->filp.f_op == &pipefifo_fops && file->filp.private_data)
        return container_of((struct pipe_inode_info *)file->filp.private_data, struct pipe_context, info);
    return (struct pipe_context *)kernel_object_lookup(kernel_objects(), file->aux,
                                                    KERNEL_OBJECT_PIPE);
}

struct pipe_inode_info *get_pipe_info(struct file *file, bool for_splice)
{
    (void)for_splice;
    return file && file->f_op == &pipefifo_fops ? file->private_data : NULL;
}

void pipe_lock(struct pipe_inode_info *pipe)
{
    mutex_lock(&pipe->mutex);
}
EXPORT_SYMBOL(pipe_lock);

void pipe_unlock(struct pipe_inode_info *pipe)
{
    mutex_unlock(&pipe->mutex);
}
EXPORT_SYMBOL(pipe_unlock);

/** @brief Snapshot unread bytes independently of page-slot occupancy.
 * @param pipe Live pipe under execution ownership or data_lock.
 * @return Unread byte count.
 */
static uint32_t pipe_buffered(const struct pipe_context *pipe)
{
    const struct pipe_inode_info *info = &pipe->info;
    uint32_t bytes = 0;
    for (unsigned int i = info->tail; i != info->head; ++i)
        bytes += info->bufs[i & (info->ring_size - 1)].len;
    return bytes;
}

/** @brief Count unused slots under execution ownership or data_lock.
 * @param pipe Live serialized pipe. @return Available slot capacity in bytes.
 */
static uint32_t pipe_space(const struct pipe_context *pipe)
{
    return (pipe->info.max_usage - pipe_occupancy(pipe->info.head, pipe->info.tail)) * TASK_PIPE_PAGE;
}

/** @brief Borrow a slot using a wrapping unsigned sequence number.
 * @param pipe Serialized pipe. @param index Occupied or admitted slot sequence.
 * @return Stable slot until an execution-owned resize.
 */
static struct pipe_buffer *pipe_slot(struct pipe_context *pipe, uint32_t index)
{
    return &pipe->info.bufs[index & (pipe->info.ring_size - 1u)];
}

static void pipe_user_page_release(struct page *page)
{
    struct pipe_user_page *backing = container_of(page, struct pipe_user_page, page);
    user_unpin_read_page(&backing->pin);
    kernel_free(backing);
}

/** @copydoc task_pipe_page_pin */
struct page *task_pipe_page_pin(struct task_struct *task, uint64_t address, int *error)
{
    struct pipe_user_page *backing = kernel_malloc_accounted(sizeof(*backing));
    if (!backing) { *error = -ENOMEM; return NULL; }
    *backing = (struct pipe_user_page){0};
    *error = user_pin_read_page_cow(task, address, &backing->pin);
    if (*error) { kernel_free(backing); return NULL; }
    struct page *page = &backing->page;
    page->head = page;
    page->phys = backing->pin.physical;
    page->virtual = mm_phys_to_virt(page->phys);
    page->release = pipe_user_page_release;
    refcount_set(&page->_refcount, 1);
    return page;
}

/** @brief Apply Linux pipe sizing while retaining byte order and per-UID accounting.
 * @param file Pinned pipe open-file description under execution ownership.
 * @param setting True to set capacity, false to query it.
 * @param bytes Requested unsigned int capacity; zero rounds up to one page.
 * @return Capacity or negative EBADF, EINVAL, EPERM, EBUSY, or ENOMEM. On
 * failure the page slices and accounting remain unchanged.
 */
int64_t task_pipe_capacity(struct task_file *file, bool setting, uint32_t bytes)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe) return -RELIEFOS_EBADF;
    if (!setting) return (pipe->info.max_usage * TASK_PIPE_PAGE);
    uint32_t capacity = round_pipe_size(bytes);
    if (!capacity) return -EINVAL;
    uint32_t slots = pipe->info.head - pipe->info.tail;
    unsigned int pages = capacity / PAGE_SIZE;
    if (pages > pipe->info.max_usage) {
        if (capacity > READ_ONCE(pipe_max_size) && !capable(CAP_SYS_RESOURCE))
            return -EPERM;
        if (pipe->owner && !task_pipe_privileged()) {
            unsigned long total = pipe->owner->pages + pages - pipe->info.nr_accounted;
            if (too_many_pipe_buffers_soft(total) || too_many_pipe_buffers_hard(total))
                return -EPERM;
        }
    }
    if (slots > pages) return -EBUSY;
    if (pages == pipe->info.max_usage) return capacity;
    struct pipe_buffer *buffers = kernel_malloc_accounted(capacity / TASK_PIPE_PAGE * sizeof(*buffers));
    if (!buffers) return -RELIEFOS_ENOMEM;
    for (uint32_t i = 0; i < slots; ++i) buffers[i] = *pipe_slot(pipe, pipe->info.tail + i);
    if (pipe->owner)
        pipe->owner->pages = pipe->owner->pages - pipe->info.ring_size + capacity / TASK_PIPE_PAGE;
    kernel_free(pipe->info.bufs);
    pipe->info.bufs = buffers;
    pipe->info.max_usage = pipe->info.ring_size = pipe->info.nr_accounted = capacity / TASK_PIPE_PAGE;
    pipe->info.tail = 0;
    pipe->info.head = slots;
    wake_up_interruptible(&pipe->info.wr_wait);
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
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe) return;
    task_file_init_filp(file);
    file->filp.f_inode = &pipe->inode;
    file->filp.f_op = &pipefifo_fops;
    file->filp.private_data = &pipe->info;
    file->filp.f_mode = OPEN_FMODE(file->flags) | FMODE_STREAM | FMODE_CAN_READ | FMODE_CAN_WRITE;
    ++pipe->info.files;
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_RDONLY) {
        ++pipe->info.writers;
        ++pipe->info.w_counter;
    }
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_WRONLY) {
        ++pipe->info.readers;
        ++pipe->info.r_counter;
    }
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, 0);
}

/**
 * @brief Release endpoint counts, wake peers and reclaim the final pipe object.
 * @param file Owned pipe description under the kernel execution lock.
 */
void task_pipe_release(struct task_file *file)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe) return;
    file->filp.private_data = NULL;
    file->filp.f_inode = NULL;
    file->filp.f_op = NULL;
    if (pipe->info.files) --pipe->info.files;
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_RDONLY) {
        if (pipe->info.writers) --pipe->info.writers;
        if (!pipe->info.writers) (void)kernel_wait_queue_wake_all(&pipe->wait_read);
    }
    if ((file->flags & RELIEFOS_O_ACCMODE) != RELIEFOS_O_WRONLY && pipe->info.readers) {
        --pipe->info.readers;
        if (!pipe->info.readers) (void)kernel_wait_queue_wake_all(&pipe->wait_write);
    }
    if (!pipe->info.readers) wake_up_interruptible(&pipe->info.wr_wait);
    if (!pipe->info.writers) wake_up_interruptible(&pipe->info.rd_wait);
    if (!pipe->info.readers && !pipe->info.writers) {
        (void)kernel_wait_queue_wake_all(&pipe->wait_read);
        (void)kernel_wait_queue_wake_all(&pipe->wait_write);
        task_pipe_destroy(pipe);
        kernel_poll_readiness_notify();
    } else {
        uint32_t events = !pipe->info.readers ? POLLERR : !pipe->info.writers ? POLLHUP : 0;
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
static int alloc_task_pipe_fd(struct task_struct *task, uint32_t pipe_handle, uint32_t flags,
                              const struct path *path)
{
    if (!task || !kernel_object_lookup(kernel_objects(), pipe_handle, KERNEL_OBJECT_PIPE))
        return -RELIEFOS_EINVAL;
    struct task_file *file;
    int fd = task_allocate_fd(task, 0, &file);
    if (fd < 0) return fd;
    file->flags = TASK_FILE_FLAG_PIPE | flags;
    task_fd_set_descriptor_flags(task, fd, (flags & RELIEFOS_O_CLOEXEC) ? RELIEFOS_FD_CLOEXEC : 0);
    file->aux = pipe_handle;
    file->node = *vfs_path_node(path);
    vfs_path_get(path, &file->filp.f_path);
    task_pipe_retain(file);
    return fd;
}

/** @copydoc task_pipe_open */
int task_pipe_open(struct task_struct *task, const struct path *path, uint32_t flags)
{
    if (!task) return -RELIEFOS_ESRCH;
    if ((flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_ACCMODE) return -RELIEFOS_EINVAL;
    struct pipe_path *identity = vfs_path_backend_context(path, &pipe_path_ops);
    if (!pipe_path_inode(identity, vfs_path_node(path))) return -ENXIO;

    struct pipe_context *pipe = identity->pipe;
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
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe) return -RELIEFOS_EBADF;
    uint64_t flags;
    raw_spin_lock_irqsave(&pipe->data_lock, flags);
    uint32_t count = pipe_buffered(pipe);
    raw_spin_unlock_irqrestore(&pipe->data_lock, flags);
    return (int)count;
}

/** @brief Consume page slices, optionally copying to prepared memory.
 * @param pipe Serialized pipe. @param buffer Prepared output, NULL to discard accepted bytes.
 * @param count Byte count bounded by buffered data.
 * Shared callers preflight that final puts touch only pipe-owned storage.
 */
static int pipe_copy_read(struct pipe_context *pipe, struct iov_iter *to, uint32_t count)
{
    uint32_t copied = 0;
    while (copied < count) {
        struct pipe_buffer *slot = pipe_slot(pipe, pipe->info.tail);
        uint32_t take = slot->len < count - copied ? slot->len : count - copied;
        bool packet = to && (slot->flags & PIPE_BUF_FLAG_PACKET);
        if (to) {
            if ((slot->flags & PIPE_BUF_FLAG_WHOLE) && take < slot->len)
                return copied ? (int)copied : -ENOBUFS;
            int err = pipe_buf_confirm(&pipe->info, slot);
            if (err) return copied ? (int)copied : err;
            if (copy_to_iter((char *)page_address(slot->page) + slot->offset, take, to) != take)
                return copied ? (int)copied : -EFAULT;
        }
        slot->offset += take;
        slot->len -= take;
        copied += take;
        if (packet || !slot->len) {
            pipe_buf_release(&pipe->info, slot);
            ++pipe->info.tail;
        }
        if (packet) break;
    }
    return (int)copied;
}

/** @brief Compute the page-tail prefix Linux can merge before adding slots.
 * @param pipe Serialized pipe. @param length Original write count.
 * @return Mergeable prefix size, zero when no complete prefix fits the last page.
 */
static uint32_t pipe_merge(struct pipe_context *pipe, uint32_t length)
{
    uint32_t prefix = length & (TASK_PIPE_PAGE - 1u);
    if (!prefix || pipe->info.head == pipe->info.tail) return 0;
    struct pipe_buffer *last = pipe_slot(pipe, pipe->info.head - 1u);
    return (last->flags & PIPE_BUF_FLAG_CAN_MERGE) && last->offset + last->len + prefix <= TASK_PIPE_PAGE ? prefix : 0;
}

/** @brief Append an admitted write using a page-tail prefix and fresh slots.
 * @param pipe Serialized pipe. @param buffer Prepared readable bytes.
 * @param length Admitted count. @param allocate Permit fallback heap pages under the writer.
 * @return Accepted bytes or ENOMEM before progress. Shared callers preflight home pages.
 */
static int pipe_copy_write(struct pipe_context *pipe, struct iov_iter *from,
                           uint32_t length, bool allocate, bool packet)
{
    uint32_t copied = packet ? 0 : pipe_merge(pipe, length);
    if (copied) {
        struct pipe_buffer *last = pipe_slot(pipe, pipe->info.head - 1u);
        if (!copy_from_iter_full((char *)page_address(last->page) + last->offset + last->len,
                                 copied, from)) return -EFAULT;
        last->len += copied;
    }
    while (copied < length && pipe_space(pipe)) {
        struct page *page = pipe->info.tmp_page;
        pipe->info.tmp_page = NULL;
        if (!page && allocate) page = alloc_page(GFP_KERNEL_ACCOUNT);
        if (!page) return copied ? (int)copied : -ENOMEM;
        uint32_t take = length - copied;
        if (take > TASK_PIPE_PAGE) take = TASK_PIPE_PAGE;
        if (!copy_from_iter_full(page_address(page), take, from)) {
            pipe->info.tmp_page = page;
            return copied ? (int)copied : -EFAULT;
        }
        *pipe_slot(pipe, pipe->info.head++) = (struct pipe_buffer){.page = page, .len = take,
            .ops = &anon_pipe_buf_ops, .flags = packet ? PIPE_BUF_FLAG_PACKET : PIPE_BUF_FLAG_CAN_MERGE};
        copied += take;
    }
    return (int)copied;
}

/** @brief Publish freed slots to writers after releasing the data lock.
 * @param pipe Stable pipe. @param was_full Full-slot state before consumption.
 * @param space Slot bytes captured in the serialized data transaction.
 * Execution gate ownership protects the queue and notification source.
 */
static void pipe_wake_writers(struct pipe_context *pipe, bool was_full, uint32_t space)
{
    if (space) wake_up_interruptible(&pipe->info.wr_wait);
    (void)kernel_wait_queue_wake_satisfied(&pipe->wait_write, space);
    if (pipe->info.poll_usage && was_full && space)
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLOUT);
}

/** @brief Wake readers after publishing data without holding data_lock.
 * @param pipe Stable pipe under execution gate ownership.
 */
static void pipe_wake_readers(struct pipe_context *pipe)
{
    wake_up_interruptible(&pipe->info.rd_wait);
    (void)kernel_wait_queue_wake_all(&pipe->wait_read);
    if (pipe->info.poll_usage)
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLIN);
}

void pipe_notify_readers(struct pipe_inode_info *info)
{
    pipe_wake_readers(container_of(info, struct pipe_context, info));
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
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->named || !result || (file->flags & (TASK_FILE_FLAG_PATH | O_DIRECT)) ||
        (writing ? (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_RDONLY :
                   (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_WRONLY)) return false;
    if (!length) { *result = 0; return true; }
    uint64_t flags;
    raw_spin_lock_irqsave(&pipe->data_lock, flags);
    uint32_t used = pipe_buffered(pipe), available = pipe_space(pipe);
    uint32_t writable = available + pipe_merge(pipe, length);
    uint32_t minimum = (file->flags & RELIEFOS_O_NONBLOCK) && length > TASK_PIPE_BUF ? 1u : length;
    if (writing ? (pipe->write_owner || !pipe->info.readers || !writable ||
                    (length <= (pipe->info.max_usage * TASK_PIPE_PAGE) && writable < minimum)) :
                  (pipe->read_owner || (!used && pipe->info.writers))) {
        raw_spin_unlock_irqrestore(&pipe->data_lock, flags);
        return false;
    }
    uint32_t limit = writing ? writable : used;
    uint32_t count = length < limit ? length : limit;
    struct kvec vec = { .iov_base = buffer, .iov_len = count };
    struct iov_iter iter;
    iov_iter_kvec(&iter, writing ? ITER_SOURCE : ITER_DEST, &vec, 1, count);
    if (writing) {
        uint32_t needed = (count - pipe_merge(pipe, count) + TASK_PIPE_PAGE - 1u) / TASK_PIPE_PAGE;
        if (needed > (pipe->info.tmp_page != NULL)) {
            raw_spin_unlock_irqrestore(&pipe->data_lock, flags);
            return false;
        }
        count = (uint32_t)pipe_copy_write(pipe, &iter, count, false, false);
    } else {
        uint32_t remaining = count;
        bool cached = pipe->info.tmp_page != NULL;
        for (uint32_t i = pipe->info.tail; remaining; ++i) {
            struct pipe_buffer *slot = pipe_slot(pipe, i);
            if (slot->ops != &anon_pipe_buf_ops || (slot->flags & PIPE_BUF_FLAG_PACKET) ||
                (remaining >= slot->len && (cached || page_count(slot->page) != 1))) {
                raw_spin_unlock_irqrestore(&pipe->data_lock, flags);
                return false;
            }
            cached = true;
            remaining -= remaining < slot->len ? remaining : slot->len;
        }
        count = pipe_copy_read(pipe, &iter, count);
    }
    uint32_t space = pipe_space(pipe);
    raw_spin_unlock_irqrestore(&pipe->data_lock, flags);
    if (count) {
        if (writing) pipe_wake_readers(pipe);
        else pipe_wake_writers(pipe, !available, space);
    }
    *result = (int)count;
    return true;
}

static ssize_t pipe_read(struct kiocb *iocb, struct iov_iter *to)
{
    struct file *filp = iocb->ki_filp;
    struct pipe_context *pipe = container_of(get_pipe_info(filp, false), struct pipe_context, info);
    size_t length = iov_iter_count(to);
    if (!length) return 0;
    kernel_wait_queue_remove(&pipe->wait_read, sched_current_task());
    if (pipe->read_owner && pipe->read_owner != sched_current_pid()) {
        kernel_wait_queue_block_current(&pipe->wait_read);
        return KERNEL_SYSCALL_BLOCKED;
    }
    bool was_full = !pipe_space(pipe);
    uint32_t used = pipe_buffered(pipe);
    uint32_t count = length < used ? length : used;
    if (count) {
        int rc = pipe_copy_read(pipe, to, count);
        if (rc > 0) pipe_wake_writers(pipe, was_full, pipe_space(pipe));
        return rc;
    }
    if (!pipe->info.writers) return 0;
    if ((filp->f_flags & O_NONBLOCK) || (iocb->ki_flags & IOCB_NOWAIT)) return -RELIEFOS_EAGAIN;
    kernel_wait_queue_block_current(&pipe->wait_read);
    return -RELIEFOS_EAGAIN;
}

static ssize_t pipe_write(struct kiocb *iocb, struct iov_iter *from)
{
    struct file *filp = iocb->ki_filp;
    struct pipe_context *pipe = container_of(get_pipe_info(filp, false), struct pipe_context, info);
    uint32_t length = iov_iter_count(from);
    bool packet = filp->f_flags & O_DIRECT;
    if (!length) return 0;
    if (!pipe->info.readers) {
        (void)sched_signal_user_task(sched_current_pid(), 13);
        return -RELIEFOS_EPIPE;
    }
    kernel_wait_queue_remove(&pipe->wait_write, sched_current_task());
    if (pipe->write_owner && pipe->write_owner != sched_current_pid()) {
        kernel_wait_queue_block_current(&pipe->wait_write);
        return KERNEL_SYSCALL_BLOCKED;
    }
    uint32_t available = pipe_space(pipe) + (packet ? 0 : pipe_merge(pipe, length));
    uint32_t minimum = ((filp->f_flags & O_NONBLOCK) || (iocb->ki_flags & IOCB_NOWAIT)) && length > TASK_PIPE_BUF ? 1u : length;
    if (length <= (pipe->info.max_usage * TASK_PIPE_PAGE) && available < minimum) {
        if ((filp->f_flags & O_NONBLOCK) || (iocb->ki_flags & IOCB_NOWAIT)) return -RELIEFOS_EAGAIN;
        kernel_wait_queue_block_current_minimum(&pipe->wait_write, length);
        return -RELIEFOS_EAGAIN;
    }
    uint32_t count = length < available ? length : available;
    int result = pipe_copy_write(pipe, from, count, true, packet);
    if (result) {
        if (result > 0) pipe_wake_readers(pipe);
        return result;
    }
    if ((filp->f_flags & O_NONBLOCK) || (iocb->ki_flags & IOCB_NOWAIT)) return -RELIEFOS_EAGAIN;
    kernel_wait_queue_block_current_minimum(&pipe->wait_write, 1);
    return -RELIEFOS_EAGAIN;
}

/** @copydoc task_pipe_reserve */
int task_pipe_reserve(struct task_file *file, bool writing, bool nonblocking)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe || (file->flags & TASK_FILE_FLAG_PATH) ||
        (writing ? (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_RDONLY :
                   (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_WRONLY)) return -EBADF;
    struct task_struct *task = sched_current_task();
    struct kernel_wait_queue *queue = writing ? &pipe->wait_write : &pipe->wait_read;
    uint32_t *owner = writing ? &pipe->write_owner : &pipe->read_owner;
    if (task->waiting_queue) kernel_wait_queue_remove(task->waiting_queue, task);
    if (*owner && *owner != task->pid) {
        kernel_wait_queue_block_current(queue);
        return KERNEL_SYSCALL_BLOCKED;
    }
    if (writing && !pipe->info.readers) {
        (void)sched_signal_user_task(task->pid, 13);
        return -EPIPE;
    }
    uint32_t ready = writing ? pipe_space(pipe) : pipe_buffered(pipe);
    if (ready) { *owner = task->pid; return (int)ready; }
    if (!writing && !pipe->info.writers) return 0;
    if (nonblocking) return -EAGAIN;
    kernel_wait_queue_block_current(queue);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @copydoc task_pipe_unreserve */
void task_pipe_unreserve(struct task_file *file, bool writing, uint32_t pid)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe) return;
    uint32_t *owner = writing ? &pipe->write_owner : &pipe->read_owner;
    if (*owner != pid) return;
    *owner = 0;
    (void)kernel_wait_queue_wake_all(writing ? &pipe->wait_write : &pipe->wait_read);
}

/** @copydoc task_pipe_peek */
uint32_t task_pipe_peek(struct task_file *file, const void **bytes)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->read_owner != sched_current_pid() || pipe->info.head == pipe->info.tail) return 0;
    struct pipe_buffer *slot = pipe_slot(pipe, pipe->info.tail);
    *bytes = (uint8_t *)page_address(slot->page) + slot->offset;
    return slot->len;
}

/** @copydoc task_pipe_peek_vectors */
uint32_t task_pipe_peek_vectors(struct task_file *file, struct iovec *vectors,
                                uint32_t slots, uint32_t length)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->read_owner != sched_current_pid()) return 0;
    uint32_t count = 0, cursor = pipe->info.tail;
    for (uint32_t i = 0; i < slots && cursor != pipe->info.head && count < length; ++i, ++cursor) {
        const struct pipe_buffer *slot = pipe_slot(pipe, cursor);
        uint32_t take = slot->len < length - count ? slot->len : length - count;
        vectors[i] = (struct iovec){.iov_base = (uint8_t *)page_address(slot->page) + slot->offset, .iov_len = take};
        count += take;
    }
    return count;
}

/** @copydoc task_pipe_consume */
void task_pipe_consume(struct task_file *file, uint32_t count)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->read_owner != sched_current_pid()) return;
    pipe_consume(&pipe->info, count);
}

void pipe_consume(struct pipe_inode_info *info, unsigned int count)
{
    struct pipe_context *pipe = container_of(info, struct pipe_context, info);
    bool was_full = !pipe_space(pipe);
    pipe_copy_read(pipe, NULL, count);
    pipe_wake_writers(pipe, was_full, pipe_space(pipe));
}

/** @copydoc task_pipe_append */
int task_pipe_append(struct task_file *file, struct page *page,
                     uint32_t offset, uint32_t length)
{
    struct pipe_context *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->write_owner != sched_current_pid()) return -EBADF;
    if (!pipe->info.readers) {
        (void)sched_signal_user_task(sched_current_pid(), 13);
        return -EPIPE;
    }
    if (!page || !length || offset >= TASK_PIPE_PAGE || length > TASK_PIPE_PAGE - offset) return -EINVAL;
    if (!pipe_space(pipe)) return -EAGAIN;
    *pipe_slot(pipe, pipe->info.head++) = (struct pipe_buffer){.page = page, .offset = offset,
        .len = length, .ops = &nosteal_pipe_buf_ops};
    pipe_wake_readers(pipe);
    return (int)length;
}

/** @copydoc task_pipe_link */
int task_pipe_link(struct task_file *input, struct task_file *output, uint32_t length,
                   bool nonblocking, bool duplicate)
{
    struct pipe_context *source = task_pipe_for_file(input), *target = task_pipe_for_file(output);
    if (!source || !target || source == target) return -EINVAL;
    int readable = task_pipe_reserve(input, false, nonblocking);
    if (readable < 0) return readable;
    int writable = task_pipe_reserve(output, true, nonblocking);
    if (writable < 0) { task_pipe_unreserve(input, false, sched_current_pid()); return writable; }
    uint32_t copied = 0, cursor = source->info.tail;
    bool was_full = !pipe_space(source);
    while (copied < length && cursor != source->info.head && pipe_space(target)) {
        struct pipe_buffer *from = pipe_slot(source, cursor);
        struct pipe_buffer slice = *from;
        uint32_t take = length - copied;
        if (take > from->len) take = from->len;
        slice.len = take;
        if (duplicate || take < from->len) {
            if (!pipe_buf_get(&source->info, &slice)) break;
            slice.flags &= ~(PIPE_BUF_FLAG_CAN_MERGE | PIPE_BUF_FLAG_GIFT);
        }
        *pipe_slot(target, target->info.head++) = slice;
        copied += take;
        if (!duplicate) {
            from->offset += take;
            from->len -= take;
            if (!from->len) { from->page = NULL; ++source->info.tail; }
        }
        ++cursor;
    }
    if (copied) {
        pipe_wake_readers(target);
        if (!duplicate) pipe_wake_writers(source, was_full, pipe_space(source));
    }
    task_pipe_unreserve(input, false, sched_current_pid());
    task_pipe_unreserve(output, true, sched_current_pid());
    return (int)copied;
}

static __poll_t pipe_poll(struct file *filp, poll_table *wait)
{
    struct pipe_inode_info *info = filp->private_data;
    struct task_file *file = task_file_from_filp(filp);
    __poll_t mask = 0;
    info->poll_usage = true;
    if (filp->f_mode & FMODE_READ) poll_wait(filp, &info->rd_wait, wait);
    if (filp->f_mode & FMODE_WRITE) poll_wait(filp, &info->wr_wait, wait);
    if (filp->f_mode & FMODE_READ) {
        if (!pipe_empty(info->head, info->tail)) mask |= POLLIN | POLLRDNORM;
        if (!info->writers && file->aux2 != info->w_counter) mask |= POLLHUP;
    }
    if (filp->f_mode & FMODE_WRITE) {
        if (!pipe_full(info->head, info->tail, info->max_usage)) mask |= POLLOUT | POLLWRNORM;
        if (!info->readers) mask |= POLLERR;
    }
    return mask;
}

static long pipe_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    if (cmd != FIONREAD) return -ENOTTY;
    int count = task_pipe_available(task_file_from_filp(filp));
    if (count < 0) return count;
    return put_user(count, (int __user *)arg);
}

const struct file_operations pipefifo_fops = {
    .read_iter = pipe_read,
    .write_iter = pipe_write,
    .poll = pipe_poll,
    .unlocked_ioctl = pipe_ioctl,
};

/**
 * @brief Open or resume a FIFO using Linux partner-generation rendezvous.
 * @param task Current task with the execution lock held.
 * @param node FIFO identity, NULL only on retry of an existing open.
 * @param flags Linux open flags; O_PATH must be handled by the caller.
 * @param path Canonical path for descriptor diagnostics.
 * @return Published descriptor, negative errno, or KERNEL_SYSCALL_BLOCKED while waiting for a partner.
 */
int task_fifo_open(struct task_struct *task, const struct storage_node *node,
                   uint32_t flags, const char *path)
{
    if (!task) return -RELIEFOS_ESRCH;
    struct task_file *file = task->fifo_open_file;
    struct pipe_context *pipe = file ? task_pipe_for_file(file) : NULL;
    if (!file) {
        if (!node) return -RELIEFOS_EINVAL;
        for (struct pipe_context *candidate = task_pipes; candidate; candidate = candidate->next) {
            if (candidate->named && candidate->node.volume_id == node->volume_id &&
                candidate->node.first_cluster == node->first_cluster && candidate->node.flags == node->flags) {
                pipe = candidate;
                break;
            }
        }
        uint32_t access = flags & RELIEFOS_O_ACCMODE;
        if (access == RELIEFOS_O_ACCMODE) return -RELIEFOS_EINVAL;
        if (access == RELIEFOS_O_WRONLY && (flags & RELIEFOS_O_NONBLOCK) && (!pipe || !pipe->info.readers))
            return -6; /* Linux ENXIO, without publishing any endpoint. */
        if (file_max_reached()) return -ENFILE;
        file = kernel_malloc(sizeof(*file));
        if (!file) return -RELIEFOS_ENOMEM;
        *file = (struct task_file){.used = 1, .node = *node, .flags = flags | TASK_FILE_FLAG_PIPE};
        int ret = storage_inode_get(node, &file->inode);
        if (ret < 0) { kernel_free(file); return ret; }
        if (!pipe) {
            pipe = task_pipe_create(node, &ret);
            if (!pipe) { (void)storage_inode_put(file->inode); kernel_free(file); return ret; }
        }
        file->aux = pipe->handle;
        /* A nonblocking reader suppresses HUP until a writer has existed. */
        file->aux2 = access == RELIEFOS_O_WRONLY ? pipe->info.r_counter : pipe->info.w_counter;
        if (access == RELIEFOS_O_RDONLY && pipe->info.writers) file->aux2 = pipe->info.w_counter - 1u;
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
        ((access == RELIEFOS_O_RDONLY && !pipe->info.writers && file->aux2 == pipe->info.w_counter) ||
         (access == RELIEFOS_O_WRONLY && !pipe->info.readers && file->aux2 == pipe->info.r_counter))) {
        /* This is a pipe rendezvous, not pending disk I/O. The blocked
         * sentinel releases the storage transaction before scheduling. */
        kernel_wait_queue_block_current(&pipe->wait_read);
        return KERNEL_SYSCALL_BLOCKED;
    }
    kernel_wait_queue_remove(&pipe->wait_read, task);
    int fd = get_unused_fd_flags(flags & O_CLOEXEC);
    if (fd < 0) { task_fifo_cancel(task); return fd; }
    file->filp.f_cred = get_task_cred(task);
    if (!file->filp.f_cred) {
        put_unused_fd(fd);
        task_fifo_cancel(task);
        return -ENOMEM;
    }
    atomic_long_set(&file->filp.f_count, 1);
    task->fifo_open_file = NULL;
    fd_install(fd, &file->filp);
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
static int ipc_prepare_pipe_output(struct task_struct *task,uint64_t pointer)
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
    struct task_struct *task = sched_current_task();
    int prep=ipc_prepare_pipe_output(task,user_ptr);if(prep)return prep;
    int error = 0;
    struct pipe_context *pipe = task_pipe_create(NULL, &error);
    if (!pipe) return error;
    struct path path = {0};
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
    struct task_struct *task = sched_current_task();
    int fds[2];
    struct task_file *read_file;
    struct task_file *write_file;
    if (flags & ~(uint32_t)(O_NONBLOCK | O_CLOEXEC | O_DIRECT)) {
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
    write_file->flags |= flags & O_DIRECT;
    read_file->filp.f_flags = task_file_status_flags(read_file);
    write_file->filp.f_flags = task_file_status_flags(write_file);
    if (flags & RELIEFOS_O_CLOEXEC) {
        task_fd_set_descriptor_flags(task, fds[0], 1);
        task_fd_set_descriptor_flags(task, fds[1], 1);
    }
    return 0;
}

#ifdef CONFIG_PROC_SYSCTL
static int proc_dopipe_max_size(const struct ctl_table *table, int write, void *buffer,
                               size_t *lenp, loff_t *ppos)
{
    struct ctl_table local = *table;
    unsigned int value = READ_ONCE(pipe_max_size);
    local.data = &value;
    int rc = proc_douintvec(&local, write, buffer, lenp, ppos);
    if (!rc && write) {
        value = round_pipe_size(value);
        if (!value) return -EINVAL;
        WRITE_ONCE(pipe_max_size, value);
    }
    return rc;
}

static struct ctl_table fs_pipe_sysctls[] = {
    { .procname = "pipe-max-size", .mode = 0644, .data = &pipe_max_size,
      .maxlen = sizeof(pipe_max_size), .proc_handler = proc_dopipe_max_size },
    { .procname = "pipe-user-pages-soft", .mode = 0644, .data = &pipe_user_pages_soft,
      .maxlen = sizeof(pipe_user_pages_soft), .proc_handler = proc_doulongvec_minmax },
    { .procname = "pipe-user-pages-hard", .mode = 0644, .data = &pipe_user_pages_hard,
      .maxlen = sizeof(pipe_user_pages_hard), .proc_handler = proc_doulongvec_minmax },
};

static int __init pipe_sysctl_init(void)
{
    register_sysctl_init("fs", fs_pipe_sysctls);
    return 0;
}
fs_initcall(pipe_sysctl_init);
#endif
