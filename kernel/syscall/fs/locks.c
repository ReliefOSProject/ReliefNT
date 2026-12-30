/* Linux byte-range locking ABI with descriptor-table and OFD ownership. */
#include <linux/fdtable.h>
#include <reliefnt/fuse.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/syscall.h>
#include <reliefnt/heap.h>
#include <linux/futex.h>
#include <reliefnt/fsnotify.h>
#include <reliefnt/fsnotify_vfs.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/wait.h>
#include <linux/errno.h>
#include <linux/fcntl.h>

#define RECORD_LOCK_MAX 256u
#define RECORD_LOCK_PENDING_INITIAL 16u
#define LOCK_END 0x7fffffffffffffffLL
struct record_lock {
    uint64_t owner;
    int32_t pid; /* -1 identifies an open-file-description lock. */
    struct fsnotify_key inode;
    int64_t start, end;
    int16_t type;
};
struct native_flock {
    int16_t type, whence;
    int32_t padding;
    int64_t start, length;
    int32_t pid, trailing_padding;
};
static struct record_lock records[RECORD_LOCK_MAX];
static struct kernel_wait_queue record_waiters;
static uint64_t next_lock_owner;
static struct record_lock_waiter {
    struct task_struct *task;
    struct record_lock request;
} *pending;
static uint32_t pending_count;
static uint32_t pending_capacity;

/** @brief Compare retained filesystem or anonymous socket identities.
 * @param a First lock key. @param b Second lock key.
 * @return True for the same inode. */
static bool same_inode(const struct fsnotify_key *a, const struct fsnotify_key *b)
{
    if (a->ops || b->ops)
        return a->ops && a->ops == b->ops && a->context == b->context &&
            a->ops->same_node(a->context, &a->node, &b->node);
    return a->node.volume_id == b->node.volume_id &&
        a->node.first_cluster == b->node.first_cluster && a->node.type == b->node.type;
}

/** @brief Capture the inode identity kept live by the descriptor's OFD.
 * @param file Borrowed canonical OFD under execution ownership.
 * @return Actual filesystem identity or a full anonymous socket inode.
 * Lock records and pending waiters retire before the OFD releases its path.
 */
static struct fsnotify_key record_lock_inode(const struct task_file *file)
{
    struct fsnotify_key inode = {0};
    if (file->flags & TASK_FILE_FLAG_SOCKET) {
        inode.node = (struct storage_node){.type = RELIEFOS_FS_TYPE_SOCKET,
            .volume_id = (uint32_t)(file->socket_ino >> 32),
            .first_cluster = (uint32_t)file->socket_ino};
    } else if (!vfs_notify_key || vfs_notify_key(&file->filp.f_path, &inode)) {
        inode.node = file->node;
    }
    return inode;
}

/** @brief Allocate a serial shared by tasks using one descriptor table.
 * @param task Current execution-owned task with a live descriptor table.
 * @return Nonzero lock owner unique among descriptor tables and OFDs. */
static uint64_t syscall_record_lock_owner(struct task_struct *task)
{
    struct files_struct *table = task->files;
    if (!table->lock_owner) table->lock_owner = __atomic_add_fetch(&next_lock_owner, 1, __ATOMIC_RELAXED);
    return table->lock_owner;
}

/** @brief Release this descriptor table's POSIX locks on a closing file or socket.
 * @param task Execution-owned table owner, nullable.
 * @param descriptor Borrowed closing descriptor or OFD, nullable.
 * OFD locks survive this operation. Wakes waiters after dropping POSIX locks. */
void syscall_record_locks_close(struct task_struct *task, struct task_file *descriptor)
{
    struct task_file *file = descriptor;
    uint64_t owner = task && task->files ? task->files->lock_owner : 0;
    if (!file || !owner) return;
#ifdef CONFIG_FUSE_FS
    if (task->fuse_closing!=file) fuse_file_flush_implicit(file,owner);
#endif
    struct fsnotify_key inode = record_lock_inode(file);
    for (unsigned i = 0; i < RECORD_LOCK_MAX; ++i)
        if (records[i].owner == owner && same_inode(&records[i].inode, &inode)) records[i].owner = 0;
    kernel_wait_queue_wake_all(&record_waiters);
}

/** @brief Release byte-range locks on the final close of an OFD.
 * @param file Canonical OFD being retired under execution ownership, nullable.
 * Clears its serial before storage reuse and wakes blocked lock requests.
 * This does not allocate or dereference userspace. */
void syscall_record_locks_release(struct task_file *file)
{
    if (!file || !file->record_lock_owner) return;
    for (unsigned i = 0; i < RECORD_LOCK_MAX; ++i)
        if (records[i].owner == file->record_lock_owner) records[i].owner = 0;
    file->record_lock_owner = 0;
    kernel_wait_queue_wake_all(&record_waiters);
}

/** @brief Test inclusive byte-range intersection.
 * @param a First borrowed normalized range. @param b Second borrowed range.
 * @return True when at least one byte is shared. */
static bool overlap(const struct record_lock *a, const struct record_lock *b)
{
    return a->start <= b->end && b->start <= a->end;
}

/** @brief Check conflicting POSIX or OFD locks from distinct owners.
 * @param a First borrowed record. @param b Second borrowed record.
 * @return True for overlapping locks on one inode with at least one writer. */
static bool conflicts(const struct record_lock *a, const struct record_lock *b)
{
    return a->owner && b->owner && a->owner != b->owner && same_inode(&a->inode, &b->inode) &&
        overlap(a, b) && (a->type == LINUX_F_WRLCK || b->type == LINUX_F_WRLCK);
}

/**
 * @brief Remove a task's pending record-lock request from deadlock tracking.
 * @param task Task whose blocked request is canceled; null is ignored.
 */
void syscall_record_lock_cancel(struct task_struct *task)
{
    if (!task) return;
    for (uint32_t i = 0; i < pending_count;) {
        if (pending[i].task != task) {
            ++i;
            continue;
        }
        for (uint32_t j = i + 1u; j < pending_count; ++j)
            pending[j - 1u] = pending[j];
        pending[--pending_count] = (struct record_lock_waiter){0};
    }
}

/**
 * @brief Grow pending record-lock request storage before registering a waiter.
 * @return Zero when one more request fits or -ENOLCK when growth fails.
 */
static int pending_reserve_one(void)
{
    uint32_t capacity;
    size_t bytes;
    struct record_lock_waiter *replacement;

    if (pending_count < pending_capacity) return 0;
    if (!pending_capacity) {
        capacity = RECORD_LOCK_PENDING_INITIAL;
    } else {
        if (pending_capacity > UINT32_MAX / 2u) return -LINUX_ENOLCK;
        capacity = pending_capacity * 2u;
    }
    bytes = (size_t)capacity * sizeof(*replacement);
    if (capacity && bytes / sizeof(*replacement) != (size_t)capacity)
        return -LINUX_ENOLCK;
    replacement = kernel_malloc(bytes);
    if (!replacement) return -LINUX_ENOLCK;
    if (pending_count)
        __builtin_memcpy(replacement, pending,
                         (size_t)pending_count * sizeof(*replacement));
    kernel_free(pending);
    pending = replacement;
    pending_capacity = capacity;
    return 0;
}

/* Linux bounds its POSIX lock deadlock walk to ten owners. */
/**
 * @brief Search POSIX lock waits for a deadlock path, excluding OFD waits.
 * @param owner Owner whose pending requests are inspected.
 * @param target Owner sought by the wait-for walk.
 * @param depth Remaining owner edges allowed in this bounded search.
 * @return True when the current wait graph reaches target.
 */
static bool waits_for(uint64_t owner, uint64_t target, unsigned depth)
{
    if (owner == target) return true;
    if (!depth) return false;
    for (uint32_t i = 0; i < pending_count; ++i) {
        if (!pending[i].task || pending[i].request.pid == -1 ||
            pending[i].request.owner != owner) continue;
        for (unsigned j = 0; j < RECORD_LOCK_MAX; ++j)
            if (conflicts(&records[j], &pending[i].request) && waits_for(records[j].owner, target, depth - 1)) return true;
    }
    return false;
}

/** @brief Append one lock to an unpublished replacement table.
 * @param destination Writable RECORD_LOCK_MAX-entry table.
 * @param count In/out occupied entry count. @param record Borrowed lock to copy.
 * @return Zero or -ENOLCK without changing a full table. */
static int insert(struct record_lock *destination, unsigned *count, const struct record_lock *record)
{
    if (*count == RECORD_LOCK_MAX) return -LINUX_ENOLCK;
    destination[(*count)++] = *record;
    return 0;
}

/** @brief Atomically replace an owner's range, splitting and merging its locks.
 * @param request Borrowed normalized POSIX or OFD lock/unlock request.
 * @return Zero after publication and wakeup, or -ENOLCK preserving prior locks.
 * Caller holds execution ownership; temporary storage can allocate. */
static int replace_range(const struct record_lock *request)
{
    struct record_lock *next = kernel_malloc(sizeof(records));
    if (!next) return -LINUX_ENOLCK;
    unsigned count = 0;
    int ret = 0;
    for (unsigned i = 0; i < RECORD_LOCK_MAX && !ret; ++i) {
        struct record_lock part = records[i];
        if (!part.owner) continue;
        if (part.owner != request->owner || !same_inode(&part.inode, &request->inode) || !overlap(&part, request)) {
            ret = insert(next, &count, &part);
            continue;
        }
        if (part.start < request->start) {
            part.end = request->start - 1;
            ret = insert(next, &count, &part);
        }
        part = records[i];
        if (!ret && part.end > request->end) {
            part.start = request->end + 1;
            ret = insert(next, &count, &part);
        }
    }
    if (!ret && request->type != LINUX_F_UNLCK) ret = insert(next, &count, request);
    if (!ret) {
        for (unsigned i = 0; i < count; ++i) {
            if (!next[i].owner) continue;
            for (unsigned j = 0; j < count; ++j) {
                if (i == j || next[j].owner != next[i].owner || next[j].type != next[i].type ||
                    !same_inode(&next[j].inode, &next[i].inode)) continue;
                if ((next[i].end == LOCK_END || next[j].start <= next[i].end + 1) &&
                    (next[j].end == LOCK_END || next[i].start <= next[j].end + 1)) {
                    if (next[j].start < next[i].start) next[i].start = next[j].start;
                    if (next[j].end > next[i].end) next[i].end = next[j].end;
                    next[j].owner = 0;
                    j = (unsigned)-1;
                }
            }
        }
        for (unsigned i = 0; i < RECORD_LOCK_MAX; ++i)
            records[i] = i < count ? next[i] : (struct record_lock){0};
        kernel_wait_queue_wake_all(&record_waiters);
    }
    kernel_free(next);
    return ret;
}

/**
 * @brief Query or update POSIX or OFD byte-range locks for the current task.
 * @param fd Descriptor naming a regular file or socket.
 * @param command F_GETLK/F_SETLK/F_SETLKW or their F_OFD counterparts.
 * @param pointer User pointer to a native flock request/result.
 * @return Zero, a blocking retry token, or a negative Linux errno.
 * Uses the syscall's retained OFD across descriptor close/reuse. Caller holds
 * execution ownership. OFD requests require l_pid=0 and report conflicts owned
 * by an OFD with l_pid=-1; only POSIX requests participate in deadlock detection.
 * Socket and device locks use a zero SEEK_END size and their actual inode identity.
 */
int64_t syscall_record_lock(int fd, uint32_t command, uint64_t pointer)
{
    struct task_struct *task = sched_current_task();
    syscall_record_lock_cancel(task);
    if (task && task->waiting_queue == &record_waiters) kernel_wait_queue_remove(&record_waiters, task);
    struct task_file *file = task_file_for_io(task, fd);
    if (!file || (file->flags & TASK_FILE_FLAG_PATH)) return -LINUX_EBADF;
    bool socket = (file->flags & TASK_FILE_FLAG_SOCKET) != 0;
    bool device = (file->flags & TASK_FILE_FLAG_DEV_NODE) != 0;
    if (!socket && !device && file->node.type != RELIEFOS_FS_TYPE_FILE) return -LINUX_EBADF;
    if (!user_range_ok(pointer, sizeof(struct native_flock))) return -LINUX_EFAULT;
    struct native_flock user;
    __builtin_memcpy(&user, (const void *)(uintptr_t)pointer, sizeof(user));
    bool ofd = command == LINUX_F_OFD_GETLK || command == LINUX_F_OFD_SETLK ||
        command == LINUX_F_OFD_SETLKW;
    bool query = command == LINUX_F_GETLK || command == LINUX_F_OFD_GETLK;
    if (user.type < LINUX_F_RDLCK || user.type > LINUX_F_UNLCK ||
        (query && user.type == LINUX_F_UNLCK) || (ofd && user.pid)) return -LINUX_EINVAL;
    int64_t start;
    if (user.whence == 0) start = 0;
    else if (user.whence == 1) start = file->filp.f_pos;
    else if (user.whence == 2 && (socket || device)) start = 0;
#ifdef CONFIG_FUSE_FS
    else if (user.whence == 2 && (file->node.flags & STORAGE_NODE_FLAG_FUSE)) {
        struct kstat status;
        int ret = vfs_path_stat(&file->filp.f_path, &status);
        if (ret) return ret;
        start = status.size;
    }
#endif
    else if (user.whence == 2) {
        int ret = storage_inode_refresh(&file->node);
        if (ret < 0) return ret;
        start = file->node.size;
    } else return -LINUX_EINVAL;
    if (__builtin_add_overflow(start, user.start, &start)) return -LINUX_EOVERFLOW;
    if (start < 0) return -LINUX_EINVAL;
    int64_t end = LOCK_END;
    if (user.length > 0 && __builtin_add_overflow(start, user.length - 1, &end)) return -LINUX_EOVERFLOW;
    if (user.length < 0) {
        if (!start) return -LINUX_EINVAL;
        end = start - 1;
        if (__builtin_add_overflow(start, user.length, &start) || start < 0) return -LINUX_EINVAL;
    }
    if (!query && ((user.type == LINUX_F_RDLCK && !file_can_read(file)) ||
        (user.type == LINUX_F_WRLCK && !file_can_write(file)))) return -LINUX_EBADF;
    if (ofd && !file->record_lock_owner)
        file->record_lock_owner = __atomic_add_fetch(&next_lock_owner, 1, __ATOMIC_RELAXED);
    struct record_lock request = {
        .owner = ofd ? file->record_lock_owner : syscall_record_lock_owner(task),
        .pid = ofd ? -1 : (int32_t)sched_task_tgid(task),
        .inode = record_lock_inode(file), .type = user.type, .start = start, .end = end};
    for (unsigned i = 0; i < RECORD_LOCK_MAX && user.type != LINUX_F_UNLCK; ++i) {
        const struct record_lock *held = &records[i];
        if (!conflicts(held, &request)) continue;
        if (query) {
            user.type = held->type;
            user.whence = 0;
            user.start = held->start;
            user.length = held->end == LOCK_END ? 0 : held->end - held->start + 1;
            user.pid = held->pid;
            goto copy_result;
        }
        if (command == LINUX_F_SETLK || command == LINUX_F_OFD_SETLK) return -LINUX_EAGAIN;
        if (!ofd && waits_for(held->owner, request.owner, 10)) return -LINUX_EDEADLK;
        int reserve = pending_reserve_one();
        if (reserve < 0) return reserve;
        pending[pending_count++] = (struct record_lock_waiter){
            .task = task,
            .request = request,
        };
        kernel_wait_queue_block_current(&record_waiters);
        return KERNEL_SYSCALL_BLOCKED;
    }
    if (!query) return replace_range(&request);
    user.type = LINUX_F_UNLCK;
copy_result:
    if (!user_range_writable(pointer, sizeof(user))) return -LINUX_EFAULT;
    __builtin_memcpy((void *)(uintptr_t)pointer, &user, sizeof(user));
    return 0;
}
