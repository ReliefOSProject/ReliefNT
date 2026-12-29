#include <reliefnt/syscall_internal.h>
#include <reliefnt/syscall.h>
#include <reliefnt/time.h>
#include <reliefnt/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#ifdef CONFIG_SWAP
#include <reliefnt/lock.h>
#include <reliefnt/memory_pressure.h>
#endif
#include <reliefnt/page_cache.h>
#include <reliefnt/device_mapping.h>
#include <reliefnt/paging.h>
#include <reliefnt/swap.h>
#include <reliefnt/usercopy.h>
#include <reliefos/fs_abi.h>
#include <linux/errno.h>
#include <linux/stat.h>
#include <linux/uio.h>
#include <reliefnt/file_limits.h>
#include <reliefnt/fuse.h>
#include "vector_internal.h"

extern void page_cache_note_write(uint64_t) __attribute__((weak));

#define REGULAR_IO_CHUNK 32768u
#define REGULAR_IO_PAGES 9u

/** One retained original physical alias; cache and PMM references differ. */
struct regular_io_page {
    uint64_t physical;
    uint16_t offset, length;
    bool cache;
    bool device;
    struct device_user_page device_page;
    struct paging_writable_alias alias;
};

/** A task owns this stage from admission until provider completion or drain. */
struct regular_io_stage {
    struct regular_io_stage *next;
    struct task *task;
    uint64_t address;
    uint32_t length, consumed, pages;
    bool writing;
    struct regular_io_page page[REGULAR_IO_PAGES];
    uint8_t bytes[];
};

/* The execution writer protects this list; task teardown invokes the common
 * cancellation path before freeing a task or its stable OFD. */
static struct regular_io_stage *regular_io_stages;

/** @brief Find the current task's owned stage under execution ownership.
 * @param task Live task. @return Borrowed stage or NULL.
 */
static struct regular_io_stage *regular_stage_find(const struct task *task)
{
    for (struct regular_io_stage *s = regular_io_stages; s; s = s->next)
        if (s->task == task) return s;
    return NULL;
}

/** @brief Retire staged bytes and original frame references after I/O drains.
 * @param task Execution-owned owner, nullable. No provider callback is made.
 */
void task_regular_io_stage_cancel(struct task *task)
{
    struct regular_io_stage **link = &regular_io_stages;
    while (*link && (*link)->task != task) link = &(*link)->next;
    if (!*link) return;
    struct regular_io_stage *s = *link;
    *link = s->next;
    for (uint32_t i = 0; i < s->pages; ++i) {
        if(s->page[i].device)device_user_page_put(&s->page[i].device_page);
        else {
            paging_writable_alias_remove(&s->page[i].alias);
            if (s->page[i].cache) page_cache_release(s->page[i].physical);
            else mm_free_page(s->page[i].physical);
        }
    }
    kernel_free(s);
}

/** @brief Snapshot one write slice or retain one read slice's physical aliases.
 * @param task Live user task under execution ownership. @param address User VA.
 * @param length Bounded nonzero byte count. @param writing Direction.
 * @return Zero, contention, or negative EFAULT/ENOMEM. No provider request exists on entry.
 * User pages must already be prepared for this outer-writer boundary.
 */
static int regular_stage_begin(struct task *task, uint64_t address,
                               uint32_t length, bool writing)
{
    if (!length || length > REGULAR_IO_CHUNK || regular_stage_find(task)) return -LINUX_EFAULT;
    int ret = swap_prepare_user_range(task, address, length, !writing);
    if (ret < 0) return ret;
    int readable = user_range_readable(address, length);
    if (readable == -LINUX_EAGAIN) return SWAP_STORAGE_CONTENDED;
    if (!(writing ? !readable : user_range_writable(address, length))) {
#ifdef CONFIG_SWAP
        /* A valid lazy/COW output may have failed only because an ordinary
         * frame was unavailable. Retry the detailed faults before submitting
         * any provider request, retaining the distinction from bad pointers. */
        if (writing || task != sched_current_task() || !kernel_execution_is_outermost() ||
            !task->syscall_file || task->syscall_file_number != LINUX_SYS_READ)
            return -LINUX_EFAULT;
        for (uint64_t page = address & ~4095ULL; page < address + length; page += 4096) {
            if (address_space_user_page_writable(sched_task_as(task), page)) continue;
            uint64_t fault_flags = 6u;
            if (paging_user_entry_kind(sched_task_as(task), page) == PAGING_USER_ENTRY_RESIDENT)
                fault_flags |= 1u;
            int fault = syscall_handle_user_page_fault_detailed(page, fault_flags, false);
            if (fault == -ENOMEM) return -ENOMEM;
            if (fault == -EAGAIN) return SWAP_STORAGE_CONTENDED;
            if (fault <= 0) return -LINUX_EFAULT;
        }
        if (!user_range_writable(address, length)) return -LINUX_EFAULT;
#else
        return -LINUX_EFAULT;
#endif
    }
    struct regular_io_stage *s = kernel_malloc(sizeof(*s) + length);
    if (!s) return -LINUX_ENOMEM;
    *s = (struct regular_io_stage){.task = task, .address = address,
        .length = length, .writing = writing, .next = regular_io_stages};
    regular_io_stages = s;
    for (uint32_t copied = 0; copied < length;) {
        uint64_t va = address + copied;
        uint64_t phys = address_space_user_page_phys(sched_task_as(task), va);
        uint64_t flags = address_space_user_page_flags(sched_task_as(task), va);
        uint32_t offset = (uint32_t)(va & 4095u), take = 4096u - offset;
        if (take > length - copied) take = length - copied;
        struct device_user_page device_page={0};
        bool device=(flags&RELIEFNT_PAGE_DEVICE)!=0;
        if(device) {
            int error=device_user_page_get(task,va,phys,flags,&device_page);
            if(error){task_regular_io_stage_cancel(task);return error;}
        }
        uint8_t *alias=device ? device_page.alias : phys ? mm_phys_to_virt(phys) : NULL;
        if (!alias) { task_regular_io_stage_cancel(task); return -LINUX_EFAULT; }
        if (writing) {
            __builtin_memcpy(s->bytes + copied, alias + offset, take);
            if(device)device_user_page_put(&device_page);
        } else {
            if (s->pages == REGULAR_IO_PAGES) {
                if(device)device_user_page_put(&device_page);
                task_regular_io_stage_cancel(task); return -LINUX_EFAULT;
            }
            if(device) {
                struct regular_io_page *page=&s->page[s->pages++];
                *page=(struct regular_io_page){.physical=phys,.offset=offset,.length=take,
                                               .device=true,.device_page=device_page};
                copied+=take;continue;
            }
            bool cache = !page_cache_retain(phys);
            if (!cache) {
                if (!mm_page_refcount(phys)) {
                    task_regular_io_stage_cancel(task); return -LINUX_EFAULT;
                }
                mm_retain_page(phys);
            }
            struct regular_io_page *page=&s->page[s->pages++];
            *page=(struct regular_io_page){.physical=phys,.offset=offset,.length=take,.cache=cache};
            paging_writable_alias_add(&page->alias,phys);
        }
        copied += take;
    }
    return 0;
}

/** @brief Copy an accepted staged-read prefix into the originally pinned pages.
 * @param s Owned read stage. @param count New bytes accepted by provider.
 * No current user address is dereferenced, including after unmap/replacement.
 */
static void regular_stage_copy_read(struct regular_io_stage *s, uint32_t count)
{
    uint32_t begin = s->consumed, end = begin + count, position = 0;
    for (uint32_t i = 0; i < s->pages && position < end; ++i) {
        struct regular_io_page *p = &s->page[i];
        uint32_t limit = position + p->length;
        if (limit > begin && position < end) {
            uint32_t first = begin > position ? begin : position;
            uint32_t last = end < limit ? end : limit;
            uint8_t *alias = p->device ? p->device_page.alias : mm_phys_to_virt(p->physical);
            __builtin_memcpy(alias + p->offset + first - position, s->bytes + first, last - first);
            if (p->cache && page_cache_note_write) page_cache_note_write(p->physical);
        }
        position = limit;
    }
}

/**
 * @brief Transfer regular-file or genuine block-node data, retaining progress across retries.
 * @param iocb Operation, current position and optional dispatcher-owned retry state.
 * @param user_buffer True for an address in the user aperture.
 * @param buffer User buffer already validated by the dispatcher for count bytes.
 * @param count Requested byte count; capped at Linux MAX_RW_COUNT.
 * @param writing Whether to write rather than read.
 * @return Bytes transferred, negative errno, or EAGAIN/BLOCKED with saved
 * retry progress. An ordinary vector owns this element's imported metadata;
 * its parent state separately accounts for earlier completed elements.
 * A vector retains the OFD reservation between completed elements until its
 * common parent completion/cancellation, so another caller cannot interleave.
 * Execution ownership is required. Ordinary files use their retained provider
 * and optional OFD-local provider capture/cursor for reads and writes, never
 * a diagnostic filename;
 * genuine block nodes use the block service. No graph/module lock spans
 * callbacks. O_APPEND stats the actual inode; sync flags flush the retained
 * provider after all accepted bytes, including across a suspended sync.
 * FUSE stages fit the negotiated request limit. A daemon EAGAIN finishes the
 * transfer with its accepted prefix when there is one.
 * Immediately committed proc diagnostic controls need no separate flush.
 * Generated controls, including cgroup commands, do not grow a stored file.
 */
static ssize_t regular_io_slice(struct kiocb *iocb, uint64_t buffer, uint64_t count,
                                bool writing, bool user_buffer)
{
    struct task *task = iocb->native_task;
    struct task_file *file = task_file_from_filp(iocb->ki_filp);
    bool positional = !iocb->native_shared_pos;
    uint64_t position = iocb->ki_pos;
    uint64_t done = 0;
    uint64_t started = time_work_counter_us();
    bool block = file->flags & TASK_FILE_FLAG_DEV_BLOCK;
    if (block && (!(file->flags & TASK_FILE_FLAG_DEV_NODE) ||
                  (file->node.flags & (STORAGE_NODE_FLAG_DEV_NODE | STORAGE_NODE_FLAG_DEV_BLOCK)) !=
                    (STORAGE_NODE_FLAG_DEV_NODE | STORAGE_NODE_FLAG_DEV_BLOCK) ||
                  file->node.first_cluster != STORAGE_DEV_KIND_DISK))
        return -LINUX_EBADF;
    bool resumable = iocb->native_replay &&
        task->syscall_file == file &&
        (task->syscall_file_number == LINUX_SYS_READ || task->syscall_file_number == LINUX_SYS_WRITE ||
         task->syscall_file_number == LINUX_SYS_PREAD64 || task->syscall_file_number == LINUX_SYS_PWRITE64 ||
         (task->vector_io && (task->syscall_file_number==LINUX_SYS_READV || task->syscall_file_number==LINUX_SYS_WRITEV ||
          task->syscall_file_number==LINUX_SYS_PREADV || task->syscall_file_number==LINUX_SYS_PWRITEV ||
          task->syscall_file_number==LINUX_SYS_PREADV2 || task->syscall_file_number==LINUX_SYS_PWRITEV2)));
    count = count > 0x7ffff000u ? 0x7ffff000u : count;
    if (file->io_owner && file->io_owner != task->pid)
        return -LINUX_EAGAIN;
#ifdef CONFIG_FUSE_FS
    if (writing && count && (file->node.flags&STORAGE_NODE_FLAG_FUSE)) {
        int rc=fuse_file_write_lock(&file->path_ref);
        if (rc) return rc;
    }
#endif
    if (resumable && task->regular_io.active) {
        buffer = task->regular_io.buffer;
        count = task->regular_io.count;
        position = task->regular_io.position;
        done = task->regular_io.done;
    } else {
        if (!positional)
            position = file->filp.f_pos;
        if (!block && writing && (iocb->ki_flags & IOCB_APPEND)) {
            struct linux_stat_abi status;
            int ret = vfs_path_stat(&file->path_ref,&status);
            if (ret < 0)
                return ret;
            if(status.st_size<0)return -LINUX_EIO;
            position = (uint64_t)status.st_size;
        }
        if (position > INT64_MAX || count > (uint64_t)INT64_MAX - position)
            return -LINUX_EINVAL;
        if (!block && writing && !(file->node.flags & (STORAGE_NODE_FLAG_PROC | STORAGE_NODE_FLAG_SYSFS |
                                                   STORAGE_NODE_FLAG_CGROUP))) {
            int ret = task_file_limit_write(task, position, &count,
                                             !task->vector_io || !task->vector_io->completed);
            if (ret) return ret;
        }
        if (resumable) {
            task->regular_io.buffer = buffer;
            task->regular_io.count = count;
            task->regular_io.position = position;
            task->regular_io.done = 0;
            task->regular_io.active = true;
            task->regular_io.syncing = false;
            task->regular_io.cgroup_limit_applied = false;
            task->regular_io.cgroup_command_bytes = 0;
        }
    }
    if (!positional)
        file->io_owner = task->pid;
    bool syncing = resumable && task->regular_io.syncing;
    int error = syncing ? task->regular_io.error_before_sync : 0;
    uint32_t chunk = REGULAR_IO_CHUNK;
#ifdef CONFIG_FUSE_FS
    if (file->node.flags & STORAGE_NODE_FLAG_FUSE) {
        uint32_t limit = fuse_file_io_limit(&file->path_ref,writing);
        if (limit && limit < chunk) chunk = limit;
    }
#endif
    while (!syncing && done < count) {
        uint32_t length = count - done > chunk ? chunk : (uint32_t)(count - done);
        uint32_t transferred = 0;
        struct regular_io_stage *stage = NULL;
        void *io_buffer = (void *)(uintptr_t)(buffer + done);
        if (user_buffer && task->kind == TASK_KIND_USER) {
            stage = regular_stage_find(task);
            if (!stage) {
                /* The previous provider callback completed before page-in;
                 * pending callbacks always retain their existing stage. */
                storage_release_task_io(task->pid);
                error = regular_stage_begin(task, buffer + done, length, writing);
                if (error == SWAP_STORAGE_CONTENDED && resumable)
                    return KERNEL_SYSCALL_SWAP_CONTENDED;
                if (error == SWAP_STORAGE_CONTENDED) error = -LINUX_EBUSY;
#ifdef CONFIG_SWAP
                if (error == -LINUX_ENOMEM && !writing && resumable &&
                    task->syscall_file_number == LINUX_SYS_READ &&
                    task == sched_current_task() && kernel_execution_is_outermost())
                    return KERNEL_SYSCALL_REGULAR_READ_RECLAIM;
#endif
                if (error) break;
                stage = regular_stage_find(task);
            }
            if (!stage || stage->writing != writing ||
                stage->address + stage->consumed != buffer + done || stage->consumed >= stage->length) {
                storage_drain_task_io(task->pid);
                task_regular_io_stage_cancel(task);
                error = -LINUX_EIO; break;
            }
            length = stage->length - stage->consumed;
            io_buffer = stage->bytes + stage->consumed;
        }
        int ret;
        if (block) {
            uint32_t disk = STORAGE_BLOCK_DISK_ID(file->node.volume_id);
            int32_t part = STORAGE_BLOCK_PARTITION(file->node.volume_id);
            ret = writing ? storage_disk_block_write(disk, part, position + done,
                                                     io_buffer, length,
                                                     &transferred)
                          : storage_disk_block_read(disk, part, position + done,
                                                    io_buffer, length, &transferred);
        } else if (writing) {
            file->read_cursor.valid = 0;
            ret = file->provider_file ? vfs_file_write(file->provider_file,position+done,
                io_buffer,length,&transferred) : vfs_path_write(&file->path_ref,position+done,
                io_buffer,length,&transferred);
        } else if(file->provider_file) {
            file->read_cursor.valid=0;
            ret=vfs_file_read(file->provider_file,position+done,io_buffer,length,&transferred);
        } else {
            bool direct_ext = (file->flags & LINUX_O_DIRECT) &&
                file->node.flags == STORAGE_NODE_FLAG_EXT_FAMILY;
            struct storage_read_cursor *cursor = direct_ext ? NULL : &file->read_cursor;
            ret = vfs_path_read_cursor(&file->path_ref, position + done, io_buffer,
                                       length, &transferred, cursor);
        }
        if (transferred > length) {
            if (stage) { storage_drain_task_io(task->pid); task_regular_io_stage_cancel(task); }
            error = -LINUX_EIO;
            break;
        }
        if (stage) {
            if (!writing && transferred) regular_stage_copy_read(stage, transferred);
            stage->consumed += transferred;
        }
        done += transferred;
        if (!positional)
            file->filp.f_pos = position + done;
        if (!block && writing && transferred) {
            file->node=*vfs_path_node(&file->path_ref);
            if (position + done > file->node.size)
                file->node.size = position + done;
            i_size_write(file_inode(iocb->ki_filp), file->node.size);
        }
        if (resumable)
            task->regular_io.done = done;
        if (resumable && transferred)
            task->regular_io.cgroup_command_bytes = 0;
        if (ret == SWAP_STORAGE_CONTENDED) {
            if (resumable && (!stage || stage->consumed < stage->length))
                return KERNEL_SYSCALL_SWAP_CONTENDED;
            ret = -LINUX_EBUSY;
        }
        bool retry = ret == KERNEL_SYSCALL_BLOCKED ||
            (ret == -LINUX_EAGAIN && !fuse_daemon_replied_eagain(task));
        if (retry) {
            if (resumable && (!stage || stage->consumed < stage->length)) return ret;
            if (stage) storage_drain_task_io(task->pid);
        } else if (ret < 0 && stage) storage_drain_task_io(task->pid);
        if (stage) task_regular_io_stage_cancel(task);
        if (retry && resumable && transferred == length)
            ret = 0;
        if (ret < 0) {
            error = ret;
            break;
        }
        if (transferred < length)
            break;
        /* Yield only after a completed storage operation, with no DMA pending.
         * The dispatcher resumes this blocking syscall with its saved progress. */
        if (resumable && done < count && time_work_counter_us() - started >= 2000) {
            storage_release_task_io(task->pid);
            return -LINUX_EAGAIN;
        }
    }
    if (writing && done && (iocb->ki_flags & IOCB_DSYNC)) {
        bool data_only = !(iocb->ki_flags & IOCB_SYNC);
        int sync;
        if (block) sync=storage_sync_disk(STORAGE_BLOCK_DISK_ID(file->node.volume_id));
#ifdef CONFIG_FUSE_FS
        else if (file->provider_file && (file->node.flags&STORAGE_NODE_FLAG_FUSE)) {
            task->fuse_daemon_eagain=false;
            sync=vfs_file_sync(file->provider_file,data_only);
        }
#endif
        else sync=vfs_path_sync_after_write(&file->path_ref,data_only);
        if (resumable && (sync==KERNEL_SYSCALL_BLOCKED ||
            (sync==-LINUX_EAGAIN && !fuse_daemon_replied_eagain(task)))) {
            task->regular_io.syncing=true;
            task->regular_io.error_before_sync=error;
            return sync;
        }
        if (sync < 0) {
            done=0;
            error=sync;
        }
    }
    if (!task->vector_io && iocb->native_replay && file->io_owner == task->pid)
        file->io_owner = 0;
    if (resumable) {
        task->regular_io.active = false;
        task->regular_io.syncing = false;
    }
    if (done) iocb->ki_pos = position + done;
    return done ? (int64_t)done : error;
}

/** @brief Consume imported segment metadata only after the provider accepts bytes.
 * Native replay presents exactly one stable segment. Kernel vectors use their
 * own address space even when issued on behalf of a userspace task.
 */
static ssize_t regular_iter(struct kiocb *iocb, struct iov_iter *iter, bool writing)
{
    if (!iocb->native_task || iov_iter_rw(iter) != writing) return -EINVAL;
    if (!iter_is_ubuf(iter) && !iter_is_iovec(iter) && !iov_iter_is_kvec(iter))
        return -EOPNOTSUPP;
    ssize_t total = 0;
    iov_iter_advance(iter, 0);
    while (iov_iter_count(iter)) {
        size_t count = iov_iter_single_seg_count(iter);
        if (!count) return total ? total : -EINVAL;
        void *base = iter_is_ubuf(iter) ? iter->ubuf : iter_is_iovec(iter) ?
                     iter_iov(iter)->iov_base : iter->kvec->iov_base;
        uintptr_t address;
        if (__builtin_add_overflow((uintptr_t)base, iter->iov_offset, &address) ||
            count > UINTPTR_MAX - address) return total ? total : -EFAULT;
        ssize_t done = regular_io_slice(iocb, address, count, writing, user_backed_iter(iter));
        if (done <= 0) return total ? total : done;
        if ((size_t)done > count) return total ? total : -EIO;
        iov_iter_advance(iter, done);
        total += done;
        if ((size_t)done < count) break;
    }
    return total;
}

static ssize_t regular_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
    return regular_iter(iocb, to, false);
}

static ssize_t regular_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
    return regular_iter(iocb, from, true);
}

/** @brief Use current provider size for END, DATA and HOLE, including unlinked files. */
static loff_t regular_llseek(struct file *filp, loff_t offset, int whence)
{
    struct task_file *file = task_file_from_filp(filp);
    if (whence < 0 || whence > 4) return -EINVAL;
    if (file->node.flags & STORAGE_NODE_FLAG_NSFS) return -ESPIPE;
    loff_t base = whence == RELIEFOS_SEEK_CUR ? filp->f_pos : 0;
    if (whence >= RELIEFOS_SEEK_END) {
        struct linux_stat_abi status;
        int rc = vfs_path_stat(&file->path_ref, &status);
        if (rc) return rc;
        if (status.st_size < 0) return -EIO;
        i_size_write(file_inode(filp), status.st_size);
        if (whence == RELIEFOS_SEEK_END) base = status.st_size;
        else {
            if (offset < 0) return -EINVAL;
            if (offset >= status.st_size) return -ENXIO;
            if (whence == 4) offset = status.st_size;
        }
    }
    loff_t position;
    if (__builtin_add_overflow(base, offset, &position) || position < 0) return -EINVAL;
    if (filp->f_pos != position) file->read_cursor.valid = 0;
    filp->f_pos = position;
    return position;
}

static const struct file_operations regular_fops = {
    .read_iter = regular_read_iter, .write_iter = regular_write_iter, .llseek = regular_llseek,
};

/** @brief Initialize the embedded inode and operations without publishing a second OFD. */
void task_regular_file_init(struct task_file *file)
{
    task_file_init_filp(file);
    struct file *filp = &file->filp;
    if (filp->f_op) return;
    const struct storage_node *node = &file->node;
    filp->f_inode->i_mode = file->flags & TASK_FILE_FLAG_DEV_BLOCK ? LINUX_S_IFBLK : LINUX_S_IFREG;
    filp->f_inode->i_ino = node->inode_generation ? node->inode_generation :
        node->entry_id ? node->entry_id : node->first_cluster ? node->first_cluster : 1;
    i_size_write(filp->f_inode, node->size);
    filp->f_mode |= FMODE_OPENED;
    if (filp->f_mode & FMODE_PATH) return;
    filp->f_mode |= FMODE_ATOMIC_POS | FMODE_CAN_READ | FMODE_CAN_WRITE;
    if (node->flags & STORAGE_NODE_FLAG_NSFS) filp->f_mode &= ~FMODE_LSEEK;
    filp->f_op = &regular_fops;
}

/** @brief Bridge one admitted syscall segment into the same synchronous iterator operations. */
int64_t syscall_regular_io(struct task *task, struct task_file *file, uint64_t buffer, uint64_t count,
                           uint64_t position, bool writing, bool positional)
{
    if (!task || !file || (file->flags & TASK_FILE_FLAG_PATH)) return -EBADF;
    task_regular_file_init(file);
    struct file *filp = &file->filp;
    struct kiocb iocb = {.ki_filp = filp, .ki_pos = positional ? (loff_t)position : filp->f_pos,
        .ki_flags = iocb_flags(filp) | (writing ? IOCB_WRITE : 0),
        .native_task = task, .native_shared_pos = !positional, .native_replay = true};
    if (task->vector_io) {
        int rc = kiocb_set_rw_flags(&iocb, (rwf_t)task->vector_io->args[5], writing);
        if (rc) return rc;
    }
    struct iov_iter iter;
    iov_iter_ubuf(&iter, writing ? ITER_SOURCE : ITER_DEST, (void *)(uintptr_t)buffer,
                  count < MAX_RW_COUNT ? count : MAX_RW_COUNT);
    ssize_t (*op)(struct kiocb *, struct iov_iter *) =
        writing ? filp->f_op->write_iter : filp->f_op->read_iter;
    return op ? op(&iocb, &iter) : -EINVAL;
}

#ifdef CONFIG_SWAP
/** @brief Reclaim and resume a scalar read before its next provider callback.
 * @param task Current task retaining the original OFD and completed prefix.
 * @param frame Borrowed original syscall registers. @return Read result,
 * private retry marker, or completed prefix/ENOMEM on terminal shortage.
 * Reclaim runs only under the outer execution writer with no staged pages,
 * provider request, graph lock or PMM lock retained. Re-entry revalidates the
 * current slice and preserves the OFD offset and any already copied prefix.
 */
int64_t syscall_regular_read_reclaim(struct task *task, const struct trap_frame *frame)
{
    if (!task || task != sched_current_task() || !frame ||
        frame->rax != LINUX_SYS_READ || frame->rip < 2 ||
        !kernel_execution_is_outermost() || !task->syscall_file ||
        task->syscall_file_number != LINUX_SYS_READ ||
        task->syscall_fd != (int32_t)frame->rdi || !task->regular_io.active ||
        task->regular_io.buffer != frame->rsi ||
        task->regular_io.count != (frame->rdx > 0x7ffff000u ? 0x7ffff000u : frame->rdx) ||
        task->regular_io.done >= task->regular_io.count ||
        task->regular_io.done > UINT64_MAX - task->regular_io.buffer ||
        regular_stage_find(task))
        return -LINUX_EFAULT;
    uint64_t address = task->regular_io.buffer + task->regular_io.done;
    memory_reclaim_fault_scope_begin(task, frame->rip - 2, address);
    int rc = memory_fault_oom(task, address);
    memory_reclaim_fault_scope_end();
    if (rc == -EAGAIN) return KERNEL_SYSCALL_BLOCKED;
    if (rc) return task->regular_io.done ? (int64_t)task->regular_io.done : -LINUX_ENOMEM;
    return syscall_regular_io(task, task->syscall_file, frame->rsi, frame->rdx, 0, false, false);
}
#endif
