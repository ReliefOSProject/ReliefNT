/* SPDX-License-Identifier: Apache-2.0 */
#include "tty.h"

/* The driver serializes producers. Interrupts only fill the current tail,
 * publish its committed prefix and queue work. The consumer runs unlocked
 * across the line discipline, which can in turn start a transmitter. */
unsigned int tty_buffer_space_avail(struct tty_port *port)
{
    int used = atomic_read(&port->buf.mem_used);
    return port->buf.mem_limit > used ? port->buf.mem_limit - used : 0;
}
EXPORT_SYMBOL_GPL(tty_buffer_space_avail);

int tty_buffer_set_limit(struct tty_port *port, int limit)
{
    if (limit < 256) return -EINVAL;
    port->buf.mem_limit = limit;
    return 0;
}
EXPORT_SYMBOL_GPL(tty_buffer_set_limit);

static size_t request_room(struct tty_port *port, size_t size)
{
    struct tty_bufhead *buf = &port->buf;
    struct tty_buffer *tail = buf->tail;
    unsigned int room = tail ? tail->size - tail->used : 0;
    if (room >= size) return size;
    size_t len = size > 4096 ? 4096 : (size + 255) & ~(size_t)255;
    if (len > tty_buffer_space_avail(port)) return room;
    struct tty_buffer *new = kmalloc(sizeof(*new) + 2 * len, GFP_ATOMIC);
    if (!new) return room;
    *new = (struct tty_buffer){ .size = len, .flags = true };
    atomic_add(len, &buf->mem_used);
    if (tail) {
        tail->commit = tail->used;
        tail->next = new;
    } else buf->head = new;
    buf->tail = new;
    return size < len ? size : len;
}

size_t tty_buffer_request_room(struct tty_port *port, size_t size)
{
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    size_t room = request_room(port, size);
    spin_unlock_irqrestore(&port->lock, flags);
    return room;
}
EXPORT_SYMBOL_GPL(tty_buffer_request_room);

size_t tty_prepare_flip_string(struct tty_port *port, u8 **chars, size_t size)
{
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    size_t n = request_room(port, size);
    if (n) {
        struct tty_buffer *b = port->buf.tail;
        *chars = char_buf_ptr(b, b->used);
        __builtin_memset(flag_buf_ptr(b, b->used), TTY_NORMAL, n);
        b->used += n;
    }
    spin_unlock_irqrestore(&port->lock, flags);
    return n;
}
EXPORT_SYMBOL_GPL(tty_prepare_flip_string);

size_t __tty_insert_flip_string_flags(struct tty_port *port, const u8 *chars,
                                      const u8 *status, bool mutable_flags, size_t size)
{
    unsigned long flags;
    size_t done = 0;
    spin_lock_irqsave(&port->lock, flags);
    while (done < size) {
        size_t n = request_room(port, size - done);
        if (!n) break;
        struct tty_buffer *b = port->buf.tail;
        __builtin_memcpy(char_buf_ptr(b, b->used), chars + done, n);
        if (mutable_flags) __builtin_memcpy(flag_buf_ptr(b, b->used), status + done, n);
        else __builtin_memset(flag_buf_ptr(b, b->used), *status, n);
        b->used += n;
        done += n;
    }
    spin_unlock_irqrestore(&port->lock, flags);
    return done;
}
EXPORT_SYMBOL(__tty_insert_flip_string_flags);

void tty_flip_buffer_push(struct tty_port *port)
{
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    if (port->buf.tail) port->buf.tail->commit = port->buf.tail->used;
    spin_unlock_irqrestore(&port->lock, flags);
    schedule_work(&port->buf.work);
}
EXPORT_SYMBOL(tty_flip_buffer_push);

static void flush_to_ldisc(struct work_struct *work)
{
    struct tty_port *port = container_of(work, struct tty_port, buf.work);
    unsigned long flags;
    mutex_lock(&port->buf.lock);
    for (;;) {
        spin_lock_irqsave(&port->lock, flags);
        struct tty_buffer *b = port->buf.head;
        if (!b || atomic_read(&port->buf.priority)) {
            spin_unlock_irqrestore(&port->lock, flags);
            break;
        }
        unsigned int size = b->commit - b->read;
        if (!size && b->next) {
            port->buf.head = b->next;
            atomic_sub(b->size, &port->buf.mem_used);
            spin_unlock_irqrestore(&port->lock, flags);
            kfree(b);
            continue;
        }
        spin_unlock_irqrestore(&port->lock, flags);
        if (!size) break;
        size_t got = port->client_ops->receive_buf(port, char_buf_ptr(b, b->read),
                                                    flag_buf_ptr(b, b->read), size);
        if (!got) break;
        b->read += got;
        struct tty_struct *tty = tty_port_tty_get(port);
        if (tty && tty->link) tty_wakeup(tty->link);
        tty_kref_put(tty);
    }
    mutex_unlock(&port->buf.lock);
}

void tty_buffer_flush_work(struct tty_port *port)
{
    if (port) flush_to_ldisc(&port->buf.work);
}

void tty_buffer_init(struct tty_port *port)
{
    port->buf.mem_limit = 640 * 1024;
    INIT_WORK(&port->buf.work, flush_to_ldisc);
    mutex_init(&port->buf.lock);
}

void tty_buffer_flush(struct tty_port *port)
{
    unsigned long flags;
    mutex_lock(&port->buf.lock);
    spin_lock_irqsave(&port->lock, flags);
    struct tty_buffer *b = port->buf.head;
    port->buf.head = port->buf.tail = NULL;
    atomic_set(&port->buf.mem_used, 0);
    spin_unlock_irqrestore(&port->lock, flags);
    while (b) {
        struct tty_buffer *next = b->next;
        kfree(b);
        b = next;
    }
    mutex_unlock(&port->buf.lock);
}

void tty_buffer_free_all(struct tty_port *port)
{
    cancel_work_sync(&port->buf.work);
    tty_buffer_flush(port);
}
