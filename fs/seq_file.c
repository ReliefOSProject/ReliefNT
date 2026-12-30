/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/err.h>
#include <linux/uio.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/export.h>

int seq_open(struct file *file, const struct seq_operations *ops)
{
    if (!ops || !ops->start || !ops->next || !ops->stop || !ops->show) return -EINVAL;
    struct seq_file *m = kzalloc(sizeof(*m), GFP_KERNEL);
    if (!m) return -ENOMEM;
    mutex_init(&m->lock);
    m->op = ops;
    m->file = file;
    file->private_data = m;
    file->f_mode &= ~FMODE_PWRITE;
    return 0;
}
EXPORT_SYMBOL(seq_open);

void *__seq_open_private(struct file *file, const struct seq_operations *ops, int size)
{
    if (size < 0) return NULL;
    void *data = kzalloc(size, GFP_KERNEL);
    if (!data) return NULL;
    if (seq_open(file, ops)) {
        kfree(data);
        return NULL;
    }
    ((struct seq_file *)file->private_data)->private = data;
    return data;
}
EXPORT_SYMBOL(__seq_open_private);

int seq_open_private(struct file *file, const struct seq_operations *ops, int size)
{
    return __seq_open_private(file, ops, size) ? 0 : -ENOMEM;
}
EXPORT_SYMBOL(seq_open_private);

int seq_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct seq_file *m = file->private_data;
    kvfree(m->buf);
    mutex_destroy(&m->lock);
    kfree(m);
    file->private_data = NULL;
    return 0;
}
EXPORT_SYMBOL(seq_release);

int seq_release_private(struct inode *inode, struct file *file)
{
    kfree(((struct seq_file *)file->private_data)->private);
    return seq_release(inode, file);
}
EXPORT_SYMBOL(seq_release_private);

static void *single_start(struct seq_file *m, loff_t *pos)
{
    (void)m;
    return *pos ? NULL : SEQ_START_TOKEN;
}

static void *single_next(struct seq_file *m, void *v, loff_t *pos)
{
    (void)m;
    (void)v;
    ++*pos;
    return NULL;
}

static void single_stop(struct seq_file *m, void *v)
{
    (void)m;
    (void)v;
}

int single_open(struct file *file, int (*show)(struct seq_file *, void *), void *data)
{
    struct seq_operations *ops = kmalloc(sizeof(*ops), GFP_KERNEL);
    if (!ops) return -ENOMEM;
    *ops = (struct seq_operations){
        .start = single_start, .next = single_next, .stop = single_stop, .show = show,
    };
    int rc = seq_open(file, ops);
    if (rc) kfree(ops);
    else ((struct seq_file *)file->private_data)->private = data;
    return rc;
}
EXPORT_SYMBOL(single_open);

int single_open_size(struct file *file, int (*show)(struct seq_file *, void *), void *data, size_t size)
{
    char *buf = kvmalloc(size, GFP_KERNEL);
    if (!buf) return -ENOMEM;
    int rc = single_open(file, show, data);
    if (rc) kvfree(buf);
    else {
        struct seq_file *m = file->private_data;
        m->buf = buf;
        m->size = size;
    }
    return rc;
}
EXPORT_SYMBOL(single_open_size);

int single_release(struct inode *inode, struct file *file)
{
    const struct seq_operations *ops = ((struct seq_file *)file->private_data)->op;
    int rc = seq_release(inode, file);
    kfree(ops);
    return rc;
}
EXPORT_SYMBOL(single_release);

static int seq_expand(struct seq_file *m)
{
    if (m->size > SIZE_MAX / 2) return -ENOMEM;
    size_t size = m->size ? 2 * m->size : PAGE_SIZE;
    char *buf = kvmalloc(size, GFP_KERNEL);
    if (!buf) return -ENOMEM;
    kvfree(m->buf);
    m->size = size;
    m->buf = buf;
    return 0;
}

/* Preserve the producer's record index separately from the byte cursor.
 * Never copy to userspace, grow the buffer, or sleep between start and stop. */
static int seq_fill(struct seq_file *m, size_t want)
{
    m->from = 0;
    if (!m->size && seq_expand(m)) return -ENOMEM;
    for (;;) {
        bool grow = false;
        int rc = 0;
        void *v = m->op->start(m, &m->index);
        while (!IS_ERR_OR_NULL(v)) {
            size_t initial = m->count;
            loff_t pos = m->index;
            int shown = m->op->show(m, v);
            if (shown) m->count = initial;
            if (shown < 0) { rc = shown; break; }
            if (seq_has_overflowed(m)) {
                m->count = initial;
                grow = !initial;
                break;
            }
            v = m->op->next(m, v, &m->index);
            if (pos == m->index) ++m->index;
            if (m->count >= want) break;
        }
        if (IS_ERR(v)) rc = PTR_ERR(v);
        m->op->stop(m, v);
        if (!grow) return m->count ? 0 : rc;
        if (seq_expand(m)) return -ENOMEM;
    }
}

static int traverse(struct seq_file *m, loff_t offset)
{
    m->index = m->from = m->count = m->read_pos = 0;
    while (offset > m->read_pos) {
        int rc = seq_fill(m, offset - m->read_pos);
        if (rc < 0) return rc;
        if (!m->count) {
            m->read_pos = offset;
            break;
        }
        size_t skip = offset - m->read_pos;
        if (skip > m->count) skip = m->count;
        m->count -= skip;
        m->from += skip;
        m->read_pos += skip;
    }
    return 0;
}

/** @brief Serve an open iterator, keeping unread bytes across short reads
 * and traversing from the start after an explicit offset change. */
ssize_t seq_read_iter(struct kiocb *iocb, struct iov_iter *iter)
{
    struct seq_file *m = iocb->ki_filp->private_data;
    ssize_t copied = 0;
    if (!iov_iter_count(iter)) return 0;
    if (iocb->ki_pos < 0) return -EINVAL;
    mutex_lock(&m->lock);
    int rc = 0;
    if (!iocb->ki_pos || m->read_pos != iocb->ki_pos) {
        rc = traverse(m, iocb->ki_pos);
        if (rc) goto out;
    }
    bool filled = false;
    while (iov_iter_count(iter)) {
        if (!m->count) {
            if (filled) break;
            rc = seq_fill(m, iov_iter_count(iter));
            if (rc || !m->count) break;
            filled = true;
        }
        size_t n = copy_to_iter(m->buf + m->from, m->count, iter);
        m->count -= n;
        m->from += n;
        copied += n;
        if (m->count) { rc = -EFAULT; break; }
    }
    m->read_pos += copied;
    iocb->ki_pos += copied;
out:
    mutex_unlock(&m->lock);
    return copied ? copied : rc;
}
EXPORT_SYMBOL(seq_read_iter);

ssize_t seq_read(struct file *file, char __user *buf, size_t size, loff_t *pos)
{
    struct kiocb iocb;
    struct iov_iter iter;
    init_sync_kiocb(&iocb, file);
    iocb.ki_pos = *pos;
    iov_iter_ubuf(&iter, ITER_DEST, buf, size);
    ssize_t rc = seq_read_iter(&iocb, &iter);
    *pos = iocb.ki_pos;
    return rc;
}
EXPORT_SYMBOL(seq_read);

loff_t seq_lseek(struct file *file, loff_t offset, int whence)
{
    struct seq_file *m = file->private_data;
    mutex_lock(&m->lock);
    loff_t ret = -EINVAL;
    if (whence == 1 && __builtin_add_overflow(offset, file->f_pos, &offset)) goto out;
    if ((whence != 0 && whence != 1) || offset < 0) goto out;
    if (offset != m->read_pos) {
        int rc = traverse(m, offset);
        if (rc) {
            traverse(m, 0);
            file->f_pos = 0;
            ret = rc;
            goto out;
        }
    }
    ret = file->f_pos = offset;
out:
    mutex_unlock(&m->lock);
    return ret;
}
EXPORT_SYMBOL(seq_lseek);

int seq_write(struct seq_file *m, const void *data, size_t len)
{
    if (len >= m->size - m->count) {
        m->count = m->size;
        return -1;
    }
    memcpy(m->buf + m->count, data, len);
    m->count += len;
    return 0;
}
EXPORT_SYMBOL(seq_write);

void seq_putc(struct seq_file *m, char c)
{
    if (m->count < m->size) m->buf[m->count++] = c;
}
EXPORT_SYMBOL(seq_putc);

void __seq_puts(struct seq_file *m, const char *s)
{
    seq_write(m, s, strlen(s));
}
EXPORT_SYMBOL(__seq_puts);

void seq_vprintf(struct seq_file *m, const char *fmt, va_list args)
{
    size_t room = m->size - m->count;
    if (!room) return;
    int n = vsnprintf(m->buf + m->count, room, fmt, args);
    if (n < 0 || (size_t)n >= room) m->count = m->size;
    else m->count += n;
}
EXPORT_SYMBOL(seq_vprintf);

void seq_printf(struct seq_file *m, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    seq_vprintf(m, fmt, args);
    va_end(args);
}
EXPORT_SYMBOL(seq_printf);

void seq_pad(struct seq_file *m, char c)
{
    while (m->count < m->pad_until && !seq_has_overflowed(m)) seq_putc(m, ' ');
    if (c) seq_putc(m, c);
}
EXPORT_SYMBOL(seq_pad);

void seq_put_decimal_ull_width(struct seq_file *m, const char *delim, unsigned long long value,
                               unsigned int width)
{
    if (delim) seq_puts(m, delim);
    seq_printf(m, "%0*llu", (int)width, value);
}
EXPORT_SYMBOL(seq_put_decimal_ull_width);

void seq_put_decimal_ull(struct seq_file *m, const char *delim, unsigned long long value)
{
    if (delim) seq_puts(m, delim);
    seq_printf(m, "%llu", value);
}
EXPORT_SYMBOL(seq_put_decimal_ull);

void seq_put_decimal_ll(struct seq_file *m, const char *delim, long long value)
{
    if (delim) seq_puts(m, delim);
    seq_printf(m, "%lld", value);
}
EXPORT_SYMBOL(seq_put_decimal_ll);

void seq_put_hex_ll(struct seq_file *m, const char *delim, unsigned long long value, unsigned int width)
{
    if (delim) seq_puts(m, delim);
    seq_printf(m, "%0*llx", (int)width, value);
}
EXPORT_SYMBOL(seq_put_hex_ll);

struct list_head *seq_list_start(struct list_head *head, loff_t pos)
{
    struct list_head *node;
    list_for_each(node, head) if (pos-- == 0) return node;
    return NULL;
}
EXPORT_SYMBOL(seq_list_start);

struct list_head *seq_list_start_head(struct list_head *head, loff_t pos)
{
    return pos ? seq_list_start(head, pos - 1) : head;
}
EXPORT_SYMBOL(seq_list_start_head);

struct list_head *seq_list_next(void *v, struct list_head *head, loff_t *pos)
{
    struct list_head *node = v;
    ++*pos;
    return node->next == head ? NULL : node->next;
}
EXPORT_SYMBOL(seq_list_next);
