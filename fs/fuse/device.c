/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/miscdevice.h>
#include "internal.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>
#include <linux/fs.h>
#include <linux/uio.h>
#include <linux/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/sched.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/usercopy.h>

static int fuse_dev_open(struct inode *inode, struct file *filp)
{
    struct task_file *file = task_file_from_filp(filp);
    struct fuse_connection *connection = fuse_connection_new();
    if (!connection) return -ENOMEM;
    filp->private_data = file->fuse_connection = connection;
    return stream_open(inode, filp);
}

static int fuse_dev_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    struct task_file *file = task_file_from_filp(filp);
    struct fuse_connection *connection = filp->private_data;
    filp->private_data = file->fuse_connection = NULL;
    if (connection) {
        fuse_disconnect(connection, -ENOTCONN);
        fuse_connection_put(connection);
    }
    return 0;
}

/** @brief Prefault the complete FUSE frame in bounded swap slices before copying.
 * @param task Borrowed current daemon. @param vectors Copied vector descriptors.
 * @param count Number of vectors. @param length Frame length in bytes.
 * @param output True to validate output pages.
 * @return Zero, negative EFAULT, or the private page-in retry marker. */
static int fuse_device_prefault(struct task_struct *task,const struct iovec *vectors,uint64_t count,
                                uint32_t length,bool output)
{
    for (uint64_t i=0; i<count && length; ++i) {
        uint64_t address=(uintptr_t)vectors[i].iov_base;
        uint32_t bytes=vectors[i].iov_len<length ? vectors[i].iov_len : length;
        if (!bytes) continue;
        for (uint32_t prepared=0; prepared<bytes;) {
            uint32_t slice=bytes-prepared;
            if (slice>SWAP_USER_RANGE_MAX) slice=SWAP_USER_RANGE_MAX;
            int rc=swap_prepare_user_range(task,address+prepared,slice,output);
            if (rc==SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
            if (rc<0) return -EFAULT;
            prepared+=slice;
        }
        if (!(output ? user_range_writable(address,bytes) : user_range_ok(address,bytes))) return -EFAULT;
        length-=bytes;
    }
    return length ? -EINVAL : 0;
}

/** @brief Copy one prevalidated frame between kernel and daemon memory.
 * @param vectors Imported daemon iovecs. @param count Number of vectors.
 * @param frame Borrowed kernel buffer. @param length Exact transfer size.
 * @param output True for scattering to the daemon, false for gathering. */
static void fuse_device_copy(const struct iovec *vectors,uint64_t count,void *frame,
                             uint32_t length,bool output)
{
    uint8_t *data=frame;
    for (uint64_t i=0; i<count && length; ++i) {
        uint32_t bytes=vectors[i].iov_len<length ? vectors[i].iov_len : length;
        if (!bytes) continue;
        if (output) __builtin_memcpy(vectors[i].iov_base,data,bytes);
        else __builtin_memcpy(data,vectors[i].iov_base,bytes);
        data+=bytes;
        length-=bytes;
    }
}

/** @brief Take a full pending frame, retaining it on a user page error.
 * @param task Borrowed daemon. @param file Live canonical FUSE OFD.
 * @param vectors Imported daemon output iovecs. @param count Vector count.
 * @param positional True for explicit offset (rejected). @param position Unused offset.
 * @param flags Native RWF flags. @return Frame bytes, private wait, or negative errno. */
static int64_t fuse_device_readv(struct task_struct *task,struct task_file *file,
                                 const struct iovec *vectors,uint64_t count,bool positional,
                                 uint64_t position,uint64_t flags)
{
    (void)position;
    if (positional) return -ESPIPE;
    if (flags) return -EOPNOTSUPP;
    if (!count) return 0;
    struct fuse_connection *connection=file->fuse_connection;
    if (!connection->mounted) return -EPERM;
    if (connection->disconnected) return -ENODEV;
    struct fuse_request *request=fuse_next_request(connection);
    if (!request) {
        if (file->flags&LINUX_O_NONBLOCK) return -EAGAIN;
        if (kernel_wait_queue_sleep_current_until(&connection->readers,0)) return -EAGAIN;
        return KERNEL_SYSCALL_BLOCKED;
    }
    bool interrupt=request->interrupt_pending && !connection->no_interrupt;
    uint32_t length=interrupt ? sizeof(struct fuse_interrupt_frame) : request->frame_size;
    uint32_t capacity=0;
    for (uint64_t i=0; i<count && capacity<length; ++i) {
        uint64_t available=vectors[i].iov_len;
        capacity+=available<length-capacity ? available : length-capacity;
    }
    if (capacity<length) {
        if (!interrupt) fuse_delivery_failed(request,-EIO);
        return -EINVAL;
    }
    int rc=fuse_device_prefault(task,vectors,count,length,true);
    if (rc) return rc;
    if (interrupt) {
        uint64_t unique=fuse_header(request)->unique;
        struct fuse_interrupt_frame frame={
            .header={.len=length,.opcode=FUSE_INTERRUPT,.unique=unique|FUSE_INTERRUPT_ID},
            .input={.unique=unique},
        };
        fuse_device_copy(vectors,count,&frame,length,true);
        request->interrupt_pending=false;
        request->interrupt_sent=true;
    } else {
        fuse_device_copy(vectors,count,request->bytes,length,true);
        fuse_delivered(request);
    }
    return length;
}

/** @brief Consume one whole reply even when the daemon supplies several vectors.
 * @param task Borrowed daemon. @param file Live canonical FUSE OFD.
 * @param vectors Imported daemon input iovecs. @param count Vector count.
 * @param positional True for explicit offset (rejected). @param position Unused offset.
 * @param flags Native RWF flags. @return Frame bytes or negative errno. */
static int64_t fuse_device_writev(struct task_struct *task,struct task_file *file,
                                  const struct iovec *vectors,uint64_t count,bool positional,
                                  uint64_t position,uint64_t flags)
{
    (void)position;
    if (positional) return -ESPIPE;
    if (flags) return -EOPNOTSUPP;
    struct fuse_connection *connection=file->fuse_connection;
    if (!connection->mounted) return -EPERM;
    if (connection->disconnected) return -ENODEV;
    uint32_t length=0;
    for (uint64_t i=0; i<count; ++i) {
        if (vectors[i].iov_len>FUSE_PACKET_LIMIT-length) return -EINVAL;
        length+=vectors[i].iov_len;
    }
    if (length<sizeof(struct fuse_out_header)) return -EINVAL;
    int rc=fuse_device_prefault(task,vectors,count,length,false);
    if (rc) return rc;
    void *message=kernel_malloc(length);
    if (!message) return -ENOMEM;
    fuse_device_copy(vectors,count,message,length,false);
    rc=fuse_receive(connection,message,length);
    kernel_free(message);
    return rc;
}

/* Both scalar and vectored I/O contain one complete FUSE frame. The VFS
 * already rejected positional access on this stream before entering us. */
static ssize_t fuse_dev_do_io(struct kiocb *iocb, struct iov_iter *iter, bool write)
{
    struct task_file *file = task_file_from_filp(iocb->ki_filp);
    struct iovec one;
    const struct iovec *vec;
    unsigned long count;
    if (!write && !iov_iter_count(iter)) return 0;
    if (iter_is_ubuf(iter)) {
        one = (struct iovec){.iov_base = (u8 *)iter->ubuf + iter->iov_offset, .iov_len = iter->count};
        vec = &one;
        count = 1;
    } else if (iter_is_iovec(iter) && !iter->iov_offset) {
        vec = iter_iov(iter);
        count = iter->nr_segs;
    } else return -EINVAL;
    struct task_struct *task = sched_current_task();
    ssize_t rc = write ? fuse_device_writev(task, file, vec, count, false, 0, 0) :
                         fuse_device_readv(task, file, vec, count, false, 0, 0);
    if (rc > 0) iov_iter_advance(iter, rc);
    return rc;
}

static ssize_t fuse_dev_read(struct kiocb *iocb, struct iov_iter *to)
{
    return fuse_dev_do_io(iocb, to, false);
}

static ssize_t fuse_dev_write(struct kiocb *iocb, struct iov_iter *from)
{
    return fuse_dev_do_io(iocb, from, true);
}

static __poll_t fuse_dev_poll(struct file *filp, poll_table *pt)
{
    (void)pt;
    struct fuse_connection *connection = filp->private_data;
    if (!connection->mounted || connection->disconnected) return POLLERR;
    __poll_t ready = POLLOUT | POLLWRNORM;
    if (fuse_next_request(connection)) ready |= POLLIN | POLLRDNORM;
    return ready;
}

static const struct file_operations fuse_dev_operations = {
    .owner = THIS_MODULE, .open = fuse_dev_open, .release = fuse_dev_release,
    .read_iter = fuse_dev_read, .write_iter = fuse_dev_write, .poll = fuse_dev_poll,
};

static struct miscdevice fuse_miscdevice = {
    .minor = FUSE_MINOR,
    .name = "fuse",
    .fops = &fuse_dev_operations,
};

static int __init fuse_dev_init(void)
{
    return misc_register(&fuse_miscdevice);
}
fs_initcall(fuse_dev_init);
