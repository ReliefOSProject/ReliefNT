/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/fcntl.h>
#include <linux/gfp.h>
#include <linux/splice.h>
#include <linux/uio.h>
#include <reliefnt/sched.h>
#include "internal.h"

/* The caller serializes producers. The buffer reference is transferred even
 * on error, which lets vmsplice drop its temporary page list unconditionally. */
ssize_t add_to_pipe(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    int err = -EAGAIN;
    if (!pipe->readers) {
        (void)sched_signal_user_task(sched_current_pid(), 13);
        err = -EPIPE;
    } else if (!pipe_full(pipe->head, pipe->tail, pipe->max_usage)) {
        pipe->bufs[pipe->head & (pipe->ring_size - 1)] = *buf;
        ++pipe->head;
        pipe_notify_readers(pipe);
        return buf->len;
    }
    pipe_buf_release(pipe, buf);
    return err;
}

ssize_t splice_to_pipe(struct pipe_inode_info *pipe, struct splice_pipe_desc *spd)
{
    ssize_t done = 0;
    int i = 0;
    if (!pipe->readers && spd->nr_pages) {
        (void)sched_signal_user_task(sched_current_pid(), 13);
        done = -EPIPE;
    } else {
        while (i < spd->nr_pages && !pipe_full(pipe->head, pipe->tail, pipe->max_usage)) {
            struct partial_page *part = &spd->partial[i];
            pipe->bufs[pipe->head & (pipe->ring_size - 1)] = (struct pipe_buffer){
                .page = spd->pages[i], .ops = spd->ops, .private = part->private,
                .offset = part->offset, .len = part->len,
            };
            ++pipe->head;
            ++i;
            done += part->len;
        }
        if (i) pipe_notify_readers(pipe);
        else if (spd->nr_pages) done = -EAGAIN;
    }
    for (; i < spd->nr_pages; ++i)
        spd->spd_release(spd, i);
    return done;
}
EXPORT_SYMBOL(splice_to_pipe);

ssize_t __splice_from_pipe(struct pipe_inode_info *pipe, struct splice_desc *sd,
                           splice_actor *actor)
{
    int rc = 0;
    sd->num_spliced = 0;
    sd->need_wakeup = false;
    while (sd->total_len) {
        if (pipe_empty(pipe->head, pipe->tail)) {
            if (pipe->writers && !sd->num_spliced) rc = -EAGAIN;
            break;
        }
        struct pipe_buffer *buf = &pipe->bufs[pipe->tail & (pipe->ring_size - 1)];
        sd->len = buf->len < sd->total_len ? buf->len : sd->total_len;
        rc = pipe_buf_confirm(pipe, buf);
        if (rc) {
            if (rc == -ENODATA) rc = 0;
            break;
        }
        rc = actor(pipe, buf, sd);
        if (rc <= 0) break;
        if ((unsigned int)rc > sd->len) { rc = -EIO; break; }
        sd->num_spliced += rc;
        sd->total_len -= rc;
        sd->pos += rc;
        pipe_consume(pipe, rc);
        if ((unsigned int)rc < sd->len) break;
    }
    return sd->num_spliced ? (ssize_t)sd->num_spliced : rc;
}
EXPORT_SYMBOL(__splice_from_pipe);

ssize_t splice_from_pipe(struct pipe_inode_info *pipe, struct file *out, loff_t *ppos,
                         size_t len, unsigned int flags, splice_actor *actor)
{
    struct splice_desc sd = { .u.file = out, .pos = *ppos, .total_len = len, .flags = flags };
    pipe_lock(pipe);
    ssize_t done = __splice_from_pipe(pipe, &sd, actor);
    pipe_unlock(pipe);
    return done;
}

static int pipe_to_file(struct pipe_inode_info *pipe, struct pipe_buffer *buf,
                        struct splice_desc *sd)
{
    (void)pipe;
    struct kvec vec = { .iov_base = (char *)page_address(buf->page) + buf->offset,
                        .iov_len = sd->len };
    struct iov_iter from;
    iov_iter_kvec(&from, ITER_SOURCE, &vec, 1, vec.iov_len);
    return vfs_iter_write(sd->u.file, &from, sd->opos, 0);
}

ssize_t iter_file_splice_write(struct pipe_inode_info *pipe, struct file *out, loff_t *ppos,
                               size_t len, unsigned int flags)
{
    struct splice_desc sd = {
        .u.file = out, .opos = ppos, .pos = *ppos, .total_len = len, .flags = flags,
    };
    pipe_lock(pipe);
    ssize_t done = __splice_from_pipe(pipe, &sd, pipe_to_file);
    pipe_unlock(pipe);
    return done;
}
EXPORT_SYMBOL(iter_file_splice_write);

ssize_t copy_splice_read(struct file *in, loff_t *ppos, struct pipe_inode_info *pipe,
                         size_t len, unsigned int flags)
{
    (void)flags;
    ssize_t done = 0, rc = 0;
    while (len && !pipe_full(pipe->head, pipe->tail, pipe->max_usage)) {
        struct page *page = alloc_page(GFP_KERNEL_ACCOUNT);
        if (!page) { rc = -ENOMEM; break; }
        struct kvec vec = { .iov_base = page_address(page),
                            .iov_len = len > PAGE_SIZE ? PAGE_SIZE : len };
        struct iov_iter to;
        iov_iter_kvec(&to, ITER_DEST, &vec, 1, vec.iov_len);
        loff_t next = *ppos;
        rc = vfs_iter_read(in, &to, &next, 0);
        if (rc <= 0 || (size_t)rc > vec.iov_len) {
            put_page(page);
            if (rc > 0) rc = -EIO;
            break;
        }
        struct pipe_buffer buf = { .page = page, .ops = &nosteal_pipe_buf_ops, .len = rc };
        rc = add_to_pipe(pipe, &buf);
        if (rc < 0) break;
        *ppos = next;
        done += rc;
        len -= rc;
        if ((size_t)rc < vec.iov_len) break;
    }
    return done ? done : rc;
}
EXPORT_SYMBOL(copy_splice_read);

ssize_t vfs_splice_read(struct file *in, loff_t *ppos, struct pipe_inode_info *pipe,
                        size_t len, unsigned int flags)
{
    if (!(in->f_mode & FMODE_READ)) return -EBADF;
    if (!in->f_op || !in->f_op->splice_read) return -EINVAL;
    if (*ppos < 0) return -EINVAL;
    if (!len) return 0;
    unsigned int slots = pipe->max_usage - pipe_occupancy(pipe->head, pipe->tail);
    if (len > (size_t)slots * PAGE_SIZE) len = (size_t)slots * PAGE_SIZE;
    if (!len) return -EAGAIN;
    if (in->f_flags & O_DIRECT) return copy_splice_read(in, ppos, pipe, len, flags);
    return in->f_op->splice_read(in, ppos, pipe, len, flags);
}
