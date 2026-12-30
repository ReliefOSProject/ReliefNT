/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SPLICE_H
#define _LINUX_SPLICE_H
#include <linux/pipe_fs_i.h>

#define SPLICE_F_MOVE     1
#define SPLICE_F_NONBLOCK 2
#define SPLICE_F_MORE     4
#define SPLICE_F_GIFT     8
#define SPLICE_F_ALL (SPLICE_F_MOVE | SPLICE_F_NONBLOCK | SPLICE_F_MORE | SPLICE_F_GIFT)

struct splice_desc {
    size_t total_len;
    unsigned int len, flags;
    union {
        void __user *userptr;
        struct file *file;
        void *data;
    } u;
    void (*splice_eof)(struct splice_desc *);
    loff_t pos;
    loff_t *opos;
    size_t num_spliced;
    bool need_wakeup;
};

struct partial_page {
    unsigned int offset, len;
    unsigned long private;
};

struct splice_pipe_desc {
    struct page **pages;
    struct partial_page *partial;
    int nr_pages;
    unsigned int nr_pages_max;
    const struct pipe_buf_operations *ops;
    void (*spd_release)(struct splice_pipe_desc *, unsigned int);
};

typedef int (splice_actor)(struct pipe_inode_info *, struct pipe_buffer *, struct splice_desc *);

/** @brief Feed a pipe to an actor while the caller owns the pipe lock. */
ssize_t __splice_from_pipe(struct pipe_inode_info *pipe, struct splice_desc *sd, splice_actor *actor);
/** @brief Consume precisely the bytes accepted by an output actor. */
ssize_t splice_from_pipe(struct pipe_inode_info *pipe, struct file *out, loff_t *ppos,
                         size_t len, unsigned int flags, splice_actor *actor);
/** @brief Publish a page list and drop every unpublished reference via spd_release. */
ssize_t splice_to_pipe(struct pipe_inode_info *pipe, struct splice_pipe_desc *spd);
/** @brief Route a splice read to the source file operations. */
ssize_t vfs_splice_read(struct file *in, loff_t *ppos, struct pipe_inode_info *pipe,
                        size_t len, unsigned int flags);
#endif
