/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>
#include <reliefnt/chrdev.h>
#include <reliefnt/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/sched.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/usercopy.h>

/** @brief Allocate a new connection owned by this open file description.
 * @param task Borrowed opener. @param file Canonical device OFD.
 * @return Zero or negative ENOMEM. No connection is shared between opens. */
static int fuse_device_open(struct task *task,struct task_file *file)
{
    (void)task;
    file->fuse_connection=fuse_connection_new();
    return file->fuse_connection ? 0 : -ENOMEM;
}

/** @brief Retire the last daemon descriptor and fail its outstanding exchanges.
 * @param file Canonical device OFD; its connection reference is consumed. */
static void fuse_device_close(struct task_file *file)
{
    struct fuse_connection *connection=file->fuse_connection;
    file->fuse_connection=NULL;
    if (!connection) return;
    fuse_disconnect(connection,-ENOTCONN);
    fuse_connection_put(connection);
}

/** @brief Prefault the complete FUSE frame in bounded swap slices before copying.
 * @param task Borrowed current daemon. @param vectors Copied vector descriptors.
 * @param count Number of vectors. @param length Frame length in bytes.
 * @param output True to validate output pages.
 * @return Zero, negative EFAULT, or the private page-in retry marker. */
static int fuse_device_prefault(struct task *task,const struct iovec *vectors,uint64_t count,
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
static int64_t fuse_device_readv(struct task *task,struct task_file *file,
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

/** @brief Take a full FUSE frame into a single contiguous buffer.
 * @param task Borrowed daemon. @param file Live canonical FUSE OFD.
 * @param buffer User output address. @param length User output capacity.
 * @return Frame bytes, private wait, or negative errno. */
static int64_t fuse_device_read(struct task *task,struct task_file *file,void *buffer,uint64_t length)
{
    if (!length) return 0;
    const struct iovec vector={.iov_base=buffer,.iov_len=length};
    return fuse_device_readv(task,file,&vector,1,false,0,0);
}

/** @brief Consume one whole reply even when the daemon supplies several vectors.
 * @param task Borrowed daemon. @param file Live canonical FUSE OFD.
 * @param vectors Imported daemon input iovecs. @param count Vector count.
 * @param positional True for explicit offset (rejected). @param position Unused offset.
 * @param flags Native RWF flags. @return Frame bytes or negative errno. */
static int64_t fuse_device_writev(struct task *task,struct task_file *file,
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

/** @brief Consume one contiguous FUSE reply.
 * @param task Borrowed daemon. @param file Live canonical FUSE OFD.
 * @param buffer User input address. @param length Full input frame size.
 * @return Frame bytes or negative errno. */
static int64_t fuse_device_write(struct task *task,struct task_file *file,const void *buffer,uint64_t length)
{
    const struct iovec vector={.iov_base=(void *)buffer,.iov_len=length};
    return fuse_device_writev(task,file,&vector,1,false,0,0);
}

/** @brief Report readable request frames and terminal connection failure.
 * @param file Borrowed FUSE OFD. @param events Interested Linux poll mask.
 * @return Filtered normal events plus unconditional terminal bits. */
static short fuse_device_poll(struct task_file *file,short events)
{
    struct fuse_connection *connection=file->fuse_connection;
    if (!connection->mounted || connection->disconnected) return POLLERR;
    short ready=POLLOUT|POLLWRNORM;
    if (fuse_next_request(connection)) ready|=POLLIN|POLLRDNORM;
    return ready&events;
}

static const struct character_file_operations fuse_device_ops={
    .open=fuse_device_open,.close=fuse_device_close,.read=fuse_device_read,
    .write=fuse_device_write,.poll=fuse_device_poll,.readv=fuse_device_readv,
    .writev=fuse_device_writev,
};

static const struct character_device_registration fuse_character={
    .major=FUSE_DEV_MAJOR,.first_minor=FUSE_DEV_MINOR,.count=1,.operations=&fuse_device_ops,
};

/** @brief Register the standard FUSE misc device during filesystem initialization.
 * @return Zero or the character-device registration error. */
static int fuse_device_init(void)
{ return character_device_register(&fuse_character); }

fs_initcall(fuse_device_init);
