/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_POLL_H
#define _LINUX_POLL_H
#include <uapi/linux/poll.h>
#include <linux/fs.h>
#include <linux/wait.h>

static inline void init_poll_funcptr(poll_table *pt, poll_queue_proc proc)
{
    pt->_qproc = proc;
    pt->_key = ~(__poll_t)0;
}

static inline bool poll_does_not_wait(const poll_table *pt)
{
    return !pt || !pt->_qproc;
}

static inline void poll_wait(struct file *filp, wait_queue_head_t *head, poll_table *pt)
{
    if (head && !poll_does_not_wait(pt)) {
        pt->_qproc(filp, head, pt);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}
#define DEFAULT_POLLMASK (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM)
static inline __poll_t vfs_poll(struct file *file, poll_table *pt)
{
    return file->f_op->poll ? file->f_op->poll(file, pt) : DEFAULT_POLLMASK;
}
#endif
