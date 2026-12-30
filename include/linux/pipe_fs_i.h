/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PIPE_FS_I_H
#define _LINUX_PIPE_FS_I_H
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/wait.h>

#define PIPE_DEF_BUFFERS 16
#define PIPE_MIN_DEF_BUFFERS 2
/** @brief Round a byte request to a power-of-two pipe ring or zero on overflow. */
unsigned int round_pipe_size(unsigned int size);
#define PIPE_BUF_FLAG_LRU       0x01
#define PIPE_BUF_FLAG_ATOMIC    0x02
#define PIPE_BUF_FLAG_GIFT      0x04
#define PIPE_BUF_FLAG_PACKET    0x08
#define PIPE_BUF_FLAG_CAN_MERGE 0x10
#define PIPE_BUF_FLAG_WHOLE     0x20

struct pipe_buffer {
    struct page *page;
    unsigned int offset, len;
    const struct pipe_buf_operations *ops;
    unsigned int flags;
    unsigned long private;
};

struct pipe_inode_info {
    struct mutex mutex;
    wait_queue_head_t rd_wait, wr_wait;
    unsigned int head, tail, max_usage, ring_size, nr_accounted;
    unsigned int readers, writers, files, r_counter, w_counter;
    bool poll_usage;
    struct page *tmp_page;
    struct fasync_struct *fasync_readers, *fasync_writers;
    struct pipe_buffer *bufs;
    struct user_struct *user;
};

struct pipe_buf_operations {
    int (*confirm)(struct pipe_inode_info *, struct pipe_buffer *);
    void (*release)(struct pipe_inode_info *, struct pipe_buffer *);
    bool (*try_steal)(struct pipe_inode_info *, struct pipe_buffer *);
    bool (*get)(struct pipe_inode_info *, struct pipe_buffer *);
};

static inline bool pipe_empty(unsigned int head, unsigned int tail) { return head == tail; }
static inline unsigned int pipe_occupancy(unsigned int head, unsigned int tail) { return head - tail; }
static inline bool pipe_full(unsigned int head, unsigned int tail, unsigned int limit)
{
    return pipe_occupancy(head, tail) >= limit;
}
static inline bool pipe_buf_get(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    return buf->ops->get(pipe, buf);
}
static inline int pipe_buf_confirm(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    return buf->ops->confirm ? buf->ops->confirm(pipe, buf) : 0;
}
static inline void pipe_buf_release(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    const struct pipe_buf_operations *ops = buf->ops;
    buf->ops = NULL;
    ops->release(pipe, buf);
}
static inline bool pipe_buf_try_steal(struct pipe_inode_info *pipe, struct pipe_buffer *buf)
{
    return buf->ops->try_steal && buf->ops->try_steal(pipe, buf);
}

struct pipe_inode_info *get_pipe_info(struct file *file, bool for_splice);
void pipe_lock(struct pipe_inode_info *pipe);
void pipe_unlock(struct pipe_inode_info *pipe);
ssize_t add_to_pipe(struct pipe_inode_info *pipe, struct pipe_buffer *buf);
bool generic_pipe_buf_get(struct pipe_inode_info *pipe, struct pipe_buffer *buf);
void generic_pipe_buf_release(struct pipe_inode_info *pipe, struct pipe_buffer *buf);
extern const struct pipe_buf_operations nosteal_pipe_buf_ops;
extern const struct file_operations pipefifo_fops;

#endif
