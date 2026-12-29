/*
 * ReliefOS IPC syscall support: anonymous pipes and descriptor endpoints.
 */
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

/** @brief Stable owner shared by pipe slots; embedded user pins never move. */
struct task_pipe_page {
    uint64_t references;
    struct pipe_storage *storage;
    struct paging_writable_alias pin;
    uint8_t *bytes;
};

/** @brief Reusable ordinary-write pages retained independently of their pipe. */
struct pipe_storage {
    uint64_t references;
    uint32_t pages, cursor;
    struct task_pipe_page page[];
};

/** @brief One occupied Linux pipe slot with independent page-slice boundaries. */
struct pipe_buffer {
    struct task_pipe_page *page;
    uint32_t offset, length;
    bool merge;
};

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
    uint32_t buffered;
    uint32_t read_owner, write_owner;
    struct pipe_buffer *buffers;
    struct pipe_storage *storage;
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

/** @brief Allocate reusable pages whose stable descriptors outlive pipe resizing.
 * @param capacity Page-rounded byte capacity. @return Owned storage or NULL.
 * Execution ownership is required; allocation never occurs under data_lock.
 */
static struct pipe_storage *pipe_storage_new(uint32_t capacity)
{
    uint32_t pages = capacity / TASK_PIPE_PAGE;
    size_t metadata = sizeof(struct pipe_storage) + pages * sizeof(struct task_pipe_page);
    struct pipe_storage *storage = kernel_malloc_accounted(metadata + capacity);
    if (!storage) return NULL;
    __builtin_memset(storage, 0, metadata);
    storage->references = 1;
    storage->pages = pages;
    for (uint32_t i = 0; i < pages; ++i) {
        storage->page[i].storage = storage;
        storage->page[i].bytes = (uint8_t *)storage + metadata + i * TASK_PIPE_PAGE;
    }
    return storage;
}

/** @brief Release storage after all its embedded page owners have retired.
 * @param storage Owned reference. The final execution-owned put frees memory.
 */
static void pipe_storage_put(struct pipe_storage *storage)
{
    if (!__atomic_sub_fetch(&storage->references, 1, __ATOMIC_ACQ_REL)) kernel_free(storage);
}

/** @brief Claim a free home page without allocation or user faults.
 * @param storage Pipe-owned storage. @return Owned page or NULL if all are referenced.
 * The pipe data lock or execution writer serializes claimers. Peer pipes may release pages.
 */
static struct task_pipe_page *pipe_storage_take(struct pipe_storage *storage)
{
    for (uint32_t i = 0; i < storage->pages; ++i) {
        uint32_t index = (storage->cursor + i) % storage->pages;
        struct task_pipe_page *page = &storage->page[index];
        uint64_t empty = 0;
        if (!__atomic_compare_exchange_n(&page->references, &empty, 1, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        __atomic_add_fetch(&storage->references, 1, __ATOMIC_RELAXED);
        storage->cursor = (index + 1) % storage->pages;
        return page;
    }
    return NULL;
}

/** @copydoc task_pipe_page_put */
void task_pipe_page_put(struct task_pipe_page *page)
{
    if (!page || __atomic_sub_fetch(&page->references, 1, __ATOMIC_ACQ_REL)) return;
    if (page->storage) pipe_storage_put(page->storage);
    else {
        if (page->pin.physical) user_unpin_read_page(&page->pin);
        kernel_free(page);
    }
}

/** @copydoc task_pipe_page_bytes */
void *task_pipe_page_bytes(struct task_pipe_page *page)
{
    return page->bytes;
}

/** @brief Allocate a stable pipe, reusable pages, slot ring and UID accounting.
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
    pipe->buffers = kernel_malloc_accounted(capacity / TASK_PIPE_PAGE * sizeof(*pipe->buffers));
    pipe->storage = pipe->buffers ? pipe_storage_new(capacity) : NULL;
    if (!pipe->storage) {
        kernel_free(pipe->buffers);
        kernel_free(pipe); if (new_owner) kernel_free(owner);
        *error = -RELIEFOS_ENOMEM; return NULL;
    }
    kernel_wait_queue_init(&pipe->wait_read);
    kernel_wait_queue_init(&pipe->wait_write);
    pipe->handle = kernel_object_insert(kernel_objects(), pipe, KERNEL_OBJECT_PIPE);
    if (!pipe->handle) {
        pipe_storage_put(pipe->storage); kernel_free(pipe->buffers);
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
    for (uint32_t i = pipe->tail; i != pipe->head; ++i)
        task_pipe_page_put(pipe->buffers[i & (pipe->capacity / TASK_PIPE_PAGE - 1u)].page);
    pipe_storage_put(pipe->storage);
    kernel_free(pipe->buffers);
    kernel_free(pipe);
}

/** @brief Resolve an endpoint's generation-checked pipe handle.
 * @param file Borrowed endpoint. @return Live pipe or NULL under execution ownership.
 */
static struct task_pipe *task_pipe_for_file(const struct task_file *file)
{
    if (!file || !(file->flags & TASK_FILE_FLAG_PIPE)) {
        return NULL;
    }
    return (struct task_pipe *)kernel_object_lookup(kernel_objects(), file->aux,
                                                    KERNEL_OBJECT_PIPE);
}

/** @brief Snapshot unread bytes independently of page-slot occupancy.
 * @param pipe Live pipe under execution ownership or data_lock.
 * @return Unread byte count.
 */
static uint32_t pipe_buffered(const struct task_pipe *pipe)
{
    return pipe->buffered;
}

/** @brief Count unused slots under execution ownership or data_lock.
 * @param pipe Live serialized pipe. @return Available slot capacity in bytes.
 */
static uint32_t pipe_space(const struct task_pipe *pipe)
{
    return (pipe->capacity / TASK_PIPE_PAGE - (pipe->head - pipe->tail)) * TASK_PIPE_PAGE;
}

/** @brief Borrow a slot using a wrapping unsigned sequence number.
 * @param pipe Serialized pipe. @param index Occupied or admitted slot sequence.
 * @return Stable slot until an execution-owned resize.
 */
static struct pipe_buffer *pipe_slot(struct task_pipe *pipe, uint32_t index)
{
    return &pipe->buffers[index & (pipe->capacity / TASK_PIPE_PAGE - 1u)];
}

/** @copydoc task_pipe_page_alloc */
struct task_pipe_page *task_pipe_page_alloc(struct task_file *file)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    struct task_pipe_page *page = pipe ? pipe_storage_take(pipe->storage) : NULL;
    if (page) return page;
    page = kernel_malloc_accounted(sizeof(*page) + TASK_PIPE_PAGE);
    if (page) *page = (struct task_pipe_page){.references = 1, .bytes = (uint8_t *)(page + 1)};
    return page;
}

/** @copydoc task_pipe_page_pin */
struct task_pipe_page *task_pipe_page_pin(struct task *task, uint64_t address, int *error)
{
    struct task_pipe_page *page = kernel_malloc_accounted(sizeof(*page));
    if (!page) { *error = -ENOMEM; return NULL; }
    *page = (struct task_pipe_page){.references = 1};
    *error = user_pin_read_page_cow(task, address, &page->pin);
    if (*error) { kernel_free(page); return NULL; }
    page->bytes = mm_phys_to_virt(page->pin.physical);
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
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe) return -RELIEFOS_EBADF;
    if (!setting) return pipe->capacity;
    if (bytes > (1u << 30)) return -RELIEFOS_EINVAL;
    uint32_t capacity = TASK_PIPE_PAGE;
    while (capacity < bytes) capacity <<= 1;
    if (!task_pipe_privileged() && capacity > TASK_PIPE_USER_MAX) return -RELIEFOS_EPERM;
    uint32_t slots = pipe->head - pipe->tail;
    if (slots > capacity / TASK_PIPE_PAGE) return -RELIEFOS_EBUSY;
    if (capacity == pipe->capacity) return capacity;
    if (capacity > pipe->capacity && pipe->owner && !task_pipe_privileged() &&
        pipe->owner->pages + (capacity - pipe->capacity) / TASK_PIPE_PAGE > TASK_PIPE_USER_SOFT_PAGES)
        return -RELIEFOS_EPERM;
    struct pipe_buffer *buffers = kernel_malloc_accounted(capacity / TASK_PIPE_PAGE * sizeof(*buffers));
    if (!buffers) return -RELIEFOS_ENOMEM;
    struct pipe_storage *storage = pipe_storage_new(capacity);
    if (!storage) { kernel_free(buffers); return -RELIEFOS_ENOMEM; }
    for (uint32_t i = 0; i < slots; ++i) buffers[i] = *pipe_slot(pipe, pipe->tail + i);
    if (pipe->owner)
        pipe->owner->pages = pipe->owner->pages - pipe->capacity / TASK_PIPE_PAGE + capacity / TASK_PIPE_PAGE;
    struct pipe_storage *old_storage = pipe->storage;
    kernel_free(pipe->buffers);
    pipe->buffers = buffers;
    pipe->storage = storage;
    pipe->capacity = capacity;
    pipe->tail = 0;
    pipe->head = slots;
    pipe_storage_put(old_storage);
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

/** @brief Consume page slices, optionally copying to prepared memory.
 * @param pipe Serialized pipe. @param buffer Prepared output, NULL to discard accepted bytes.
 * @param count Byte count bounded by buffered data.
 * Shared callers preflight that final puts touch only pipe-owned storage.
 */
static void pipe_copy_read(struct task_pipe *pipe, void *buffer, uint32_t count)
{
    uint32_t copied = 0;
    while (copied < count) {
        struct pipe_buffer *slot = pipe_slot(pipe, pipe->tail);
        uint32_t take = slot->length < count - copied ? slot->length : count - copied;
        if (buffer) __builtin_memcpy((uint8_t *)buffer + copied, slot->page->bytes + slot->offset, take);
        slot->offset += take;
        slot->length -= take;
        pipe->buffered -= take;
        copied += take;
        if (!slot->length) {
            struct task_pipe_page *page = slot->page;
            slot->page = NULL;
            ++pipe->tail;
            task_pipe_page_put(page);
        }
    }
}

/** @brief Compute the page-tail prefix Linux can merge before adding slots.
 * @param pipe Serialized pipe. @param length Original write count.
 * @return Mergeable prefix size, zero when no complete prefix fits the last page.
 */
static uint32_t pipe_merge(struct task_pipe *pipe, uint32_t length)
{
    uint32_t prefix = length & (TASK_PIPE_PAGE - 1u);
    if (!prefix || pipe->head == pipe->tail) return 0;
    struct pipe_buffer *last = pipe_slot(pipe, pipe->head - 1u);
    return last->merge && last->offset + last->length + prefix <= TASK_PIPE_PAGE ? prefix : 0;
}

/** @brief Append an admitted write using a page-tail prefix and fresh slots.
 * @param pipe Serialized pipe. @param buffer Prepared readable bytes.
 * @param length Admitted count. @param allocate Permit fallback heap pages under the writer.
 * @return Accepted bytes or ENOMEM before progress. Shared callers preflight home pages.
 */
static int pipe_copy_write(struct task_pipe *pipe, const void *buffer, uint32_t length, bool allocate)
{
    uint32_t copied = pipe_merge(pipe, length);
    if (copied) {
        struct pipe_buffer *last = pipe_slot(pipe, pipe->head - 1u);
        __builtin_memcpy(last->page->bytes + last->offset + last->length, buffer, copied);
        last->length += copied;
        pipe->buffered += copied;
    }
    while (copied < length && pipe_space(pipe)) {
        struct task_pipe_page *page = pipe_storage_take(pipe->storage);
        if (!page && allocate) {
            page = kernel_malloc_accounted(sizeof(*page) + TASK_PIPE_PAGE);
            if (page) *page = (struct task_pipe_page){.references = 1, .bytes = (uint8_t *)(page + 1)};
        }
        if (!page) return copied ? (int)copied : -ENOMEM;
        uint32_t take = length - copied;
        if (take > TASK_PIPE_PAGE) take = TASK_PIPE_PAGE;
        __builtin_memcpy(page->bytes, (const uint8_t *)buffer + copied, take);
        *pipe_slot(pipe, pipe->head++) = (struct pipe_buffer){.page = page, .length = take, .merge = true};
        pipe->buffered += take;
        copied += take;
    }
    return (int)copied;
}

/** @brief Publish freed slots to writers after releasing the data lock.
 * @param pipe Stable pipe. @param was_full Full-slot state before consumption.
 * @param space Slot bytes captured in the serialized data transaction.
 * Execution gate ownership protects the queue and notification source.
 */
static void pipe_wake_writers(struct task_pipe *pipe, bool was_full, uint32_t space)
{
    (void)kernel_wait_queue_wake_satisfied(&pipe->wait_write, space);
    if (pipe->poll_seen && was_full && space)
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLOUT);
}

/** @brief Wake readers after publishing data without holding data_lock.
 * @param pipe Stable pipe under execution gate ownership.
 */
static void pipe_wake_readers(struct task_pipe *pipe)
{
    (void)kernel_wait_queue_wake_all(&pipe->wait_read);
    if (pipe->poll_seen)
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_PIPE, pipe->handle, POLLIN);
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
    uint32_t used = pipe_buffered(pipe), available = pipe_space(pipe);
    uint32_t writable = available + pipe_merge(pipe, length);
    uint32_t minimum = (file->flags & RELIEFOS_O_NONBLOCK) && length > TASK_PIPE_BUF ? 1u : length;
    if (writing ? (pipe->write_owner || !pipe->readers || !writable ||
                    (length <= pipe->capacity && writable < minimum)) :
                  (pipe->read_owner || (!used && pipe->writers))) {
        kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
        return false;
    }
    uint32_t limit = writing ? writable : used;
    uint32_t count = length < limit ? length : limit;
    if (writing) {
        uint32_t needed = (count - pipe_merge(pipe, count) + TASK_PIPE_PAGE - 1u) / TASK_PIPE_PAGE;
        uint32_t free = 0;
        for (uint32_t i = 0; i < pipe->storage->pages && free < needed; ++i)
            if (!__atomic_load_n(&pipe->storage->page[i].references, __ATOMIC_RELAXED)) ++free;
        if (free < needed) {
            kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
            return false;
        }
        count = (uint32_t)pipe_copy_write(pipe, buffer, count, false);
    } else {
        uint32_t remaining = count;
        for (uint32_t i = pipe->tail; remaining; ++i) {
            struct pipe_buffer *slot = pipe_slot(pipe, i);
            if (slot->page->storage != pipe->storage) {
                kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
                return false;
            }
            remaining -= remaining < slot->length ? remaining : slot->length;
        }
        pipe_copy_read(pipe, buffer, count);
    }
    uint32_t space = pipe_space(pipe);
    kernel_spin_unlock_irqrestore(&pipe->data_lock, flags);
    if (count) {
        if (writing) pipe_wake_readers(pipe);
        else pipe_wake_writers(pipe, !available, space);
    }
    *result = (int)count;
    return true;
}

/** @brief Read available pipe bytes, distinguishing EOF and a waiting writer.
 * @param file Pinned description under exclusive execution ownership.
 * @param buffer Prepared writable destination for length bytes.
 * @param length Maximum byte count. @return Bytes, EOF, EBADF/EAGAIN, or BLOCKED
 * while a retained splice invocation owns the input head.
 * Exclusive gate ownership permits page release and serializes
 * condition checks with wait registration, preventing check-to-sleep races.
 */
int task_pipe_read(struct task_file *file, void *buffer, uint32_t length)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_WRONLY) return -RELIEFOS_EBADF;
    if (!length) return 0;
    kernel_wait_queue_remove(&pipe->wait_read, sched_current_task());
    if (pipe->read_owner && pipe->read_owner != sched_current_pid()) {
        kernel_wait_queue_block_current(&pipe->wait_read);
        return KERNEL_SYSCALL_BLOCKED;
    }
    bool was_full = !pipe_space(pipe);
    uint32_t used = pipe_buffered(pipe);
    uint32_t count = length < used ? length : used;
    pipe_copy_read(pipe, buffer, count);
    if (count) {
        pipe_wake_writers(pipe, was_full, pipe_space(pipe));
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
 * @param length Requested bytes. @return Bytes, EBADF/EPIPE/EAGAIN, or BLOCKED
 * while a retained splice invocation owns the output slots.
 * Exclusive gate ownership covers admission and copying, including page
 * allocation and release without a spinlock. Gate ownership makes sleep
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
    if (pipe->write_owner && pipe->write_owner != sched_current_pid()) {
        kernel_wait_queue_block_current(&pipe->wait_write);
        return KERNEL_SYSCALL_BLOCKED;
    }
    uint32_t available = pipe_space(pipe) + pipe_merge(pipe, length);
    uint32_t minimum = (file->flags & RELIEFOS_O_NONBLOCK) && length > TASK_PIPE_BUF ? 1u : length;
    if (length <= pipe->capacity && available < minimum) {
        if (file->flags & RELIEFOS_O_NONBLOCK) return -RELIEFOS_EAGAIN;
        kernel_wait_queue_block_current_minimum(&pipe->wait_write, length);
        return -RELIEFOS_EAGAIN;
    }
    uint32_t count = length < available ? length : available;
    int result = pipe_copy_write(pipe, buffer, count, true);
    if (result) {
        if (result > 0) pipe_wake_readers(pipe);
        return result;
    }
    if (file->flags & RELIEFOS_O_NONBLOCK) return -RELIEFOS_EAGAIN;
    kernel_wait_queue_block_current_minimum(&pipe->wait_write, 1);
    return -RELIEFOS_EAGAIN;
}

/** @copydoc task_pipe_reserve */
int task_pipe_reserve(struct task_file *file, bool writing, bool nonblocking)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || (file->flags & TASK_FILE_FLAG_PATH) ||
        (writing ? (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_RDONLY :
                   (file->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_WRONLY)) return -EBADF;
    struct task *task = sched_current_task();
    struct kernel_wait_queue *queue = writing ? &pipe->wait_write : &pipe->wait_read;
    uint32_t *owner = writing ? &pipe->write_owner : &pipe->read_owner;
    if (task->waiting_queue) kernel_wait_queue_remove(task->waiting_queue, task);
    if (*owner && *owner != task->pid) {
        kernel_wait_queue_block_current(queue);
        return KERNEL_SYSCALL_BLOCKED;
    }
    if (writing && !pipe->readers) {
        (void)sched_signal_user_task(task->pid, 13);
        return -EPIPE;
    }
    uint32_t ready = writing ? pipe_space(pipe) : pipe_buffered(pipe);
    if (ready) { *owner = task->pid; return (int)ready; }
    if (!writing && !pipe->writers) return 0;
    if (nonblocking) return -EAGAIN;
    kernel_wait_queue_block_current(queue);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @copydoc task_pipe_unreserve */
void task_pipe_unreserve(struct task_file *file, bool writing, uint32_t pid)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe) return;
    uint32_t *owner = writing ? &pipe->write_owner : &pipe->read_owner;
    if (*owner != pid) return;
    *owner = 0;
    (void)kernel_wait_queue_wake_all(writing ? &pipe->wait_write : &pipe->wait_read);
}

/** @copydoc task_pipe_peek */
uint32_t task_pipe_peek(struct task_file *file, const void **bytes)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->read_owner != sched_current_pid() || pipe->head == pipe->tail) return 0;
    struct pipe_buffer *slot = pipe_slot(pipe, pipe->tail);
    *bytes = slot->page->bytes + slot->offset;
    return slot->length;
}

/** @copydoc task_pipe_peek_vectors */
uint32_t task_pipe_peek_vectors(struct task_file *file, struct iovec *vectors,
                                uint32_t slots, uint32_t length)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->read_owner != sched_current_pid()) return 0;
    uint32_t count = 0, cursor = pipe->tail;
    for (uint32_t i = 0; i < slots && cursor != pipe->head && count < length; ++i, ++cursor) {
        const struct pipe_buffer *slot = pipe_slot(pipe, cursor);
        uint32_t take = slot->length < length - count ? slot->length : length - count;
        vectors[i] = (struct iovec){.iov_base = slot->page->bytes + slot->offset, .iov_len = take};
        count += take;
    }
    return count;
}

/** @copydoc task_pipe_consume */
void task_pipe_consume(struct task_file *file, uint32_t count)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->read_owner != sched_current_pid()) return;
    bool was_full = !pipe_space(pipe);
    pipe_copy_read(pipe, NULL, count);
    pipe_wake_writers(pipe, was_full, pipe_space(pipe));
}

/** @copydoc task_pipe_append */
int task_pipe_append(struct task_file *file, struct task_pipe_page *page,
                     uint32_t offset, uint32_t length)
{
    struct task_pipe *pipe = task_pipe_for_file(file);
    if (!pipe || pipe->write_owner != sched_current_pid()) return -EBADF;
    if (!pipe->readers) {
        (void)sched_signal_user_task(sched_current_pid(), 13);
        return -EPIPE;
    }
    if (!page || !length || offset >= TASK_PIPE_PAGE || length > TASK_PIPE_PAGE - offset) return -EINVAL;
    if (!pipe_space(pipe)) return -EAGAIN;
    *pipe_slot(pipe, pipe->head++) = (struct pipe_buffer){.page = page, .offset = offset, .length = length};
    pipe->buffered += length;
    pipe_wake_readers(pipe);
    return (int)length;
}

/** @copydoc task_pipe_link */
int task_pipe_link(struct task_file *input, struct task_file *output, uint32_t length,
                   bool nonblocking, bool duplicate)
{
    struct task_pipe *source = task_pipe_for_file(input), *target = task_pipe_for_file(output);
    if (!source || !target || source == target) return -EINVAL;
    int readable = task_pipe_reserve(input, false, nonblocking);
    if (readable < 0) return readable;
    int writable = task_pipe_reserve(output, true, nonblocking);
    if (writable < 0) { task_pipe_unreserve(input, false, sched_current_pid()); return writable; }
    uint32_t copied = 0, cursor = source->tail;
    bool was_full = !pipe_space(source);
    while (copied < length && cursor != source->head && pipe_space(target)) {
        struct pipe_buffer *from = pipe_slot(source, cursor);
        struct pipe_buffer slice = *from;
        uint32_t take = length - copied;
        if (take > from->length) take = from->length;
        slice.length = take;
        if (duplicate || take < from->length) {
            __atomic_add_fetch(&slice.page->references, 1, __ATOMIC_RELAXED);
            slice.merge = false;
        }
        *pipe_slot(target, target->head++) = slice;
        target->buffered += take;
        copied += take;
        if (!duplicate) {
            source->buffered -= take;
            from->offset += take;
            from->length -= take;
            if (!from->length) { from->page = NULL; ++source->tail; }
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
        } else if ((events & POLLOUT) && pipe_space(pipe)) {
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
    file->filp.f_cred = destination->filp.f_cred;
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
