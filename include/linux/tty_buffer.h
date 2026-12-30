/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_TTY_BUFFER_H
#define _LINUX_TTY_BUFFER_H
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/atomic.h>

struct tty_buffer {
    struct tty_buffer *next;
    unsigned int used, size, commit, read;
    bool flags;
    unsigned int lookahead;
    u8 data[];
};
static inline u8 *char_buf_ptr(struct tty_buffer *b, unsigned int ofs) { return b->data + ofs; }
static inline u8 *flag_buf_ptr(struct tty_buffer *b, unsigned int ofs) { return b->data + b->size + ofs; }

struct tty_bufhead {
    struct tty_buffer *head;
    struct work_struct work;
    struct mutex lock;
    atomic_t priority;
    atomic_t mem_used;
    int mem_limit;
    struct tty_buffer *tail;
};
#endif
