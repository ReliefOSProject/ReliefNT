/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SEQ_FILE_H
#define _LINUX_SEQ_FILE_H
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/stdarg.h>

struct seq_operations;
struct seq_file {
    char *buf;
    size_t size, from, count, pad_until;
    loff_t index, read_pos;
    struct mutex lock;
    const struct seq_operations *op;
    int poll_event;
    const struct file *file;
    void *private;
};

struct seq_operations {
    void *(*start)(struct seq_file *, loff_t *);
    void (*stop)(struct seq_file *, void *);
    void *(*next)(struct seq_file *, void *, loff_t *);
    int (*show)(struct seq_file *, void *);
};

#define SEQ_SKIP 1
#define SEQ_START_TOKEN ((void *)1)
static inline bool seq_has_overflowed(struct seq_file *m) { return m->count == m->size; }
static inline size_t seq_get_buf(struct seq_file *m, char **bufp)
{
    *bufp = m->count == m->size ? NULL : m->buf + m->count;
    return m->size - m->count;
}
static inline void seq_commit(struct seq_file *m, int num)
{
    if (num < 0 || (size_t)num > m->size - m->count) m->count = m->size;
    else m->count += num;
}
static inline void seq_setwidth(struct seq_file *m, size_t size) { m->pad_until = m->count + size; }

int seq_open(struct file *file, const struct seq_operations *ops);
void *__seq_open_private(struct file *file, const struct seq_operations *ops, int size);
int seq_open_private(struct file *file, const struct seq_operations *ops, int size);
int seq_release(struct inode *inode, struct file *file);
int seq_release_private(struct inode *inode, struct file *file);
int single_open(struct file *file, int (*show)(struct seq_file *, void *), void *data);
int single_open_size(struct file *file, int (*show)(struct seq_file *, void *), void *data, size_t size);
int single_release(struct inode *inode, struct file *file);
ssize_t seq_read(struct file *file, char __user *buf, size_t size, loff_t *pos);
ssize_t seq_read_iter(struct kiocb *iocb, struct iov_iter *iter);
loff_t seq_lseek(struct file *file, loff_t offset, int whence);
void seq_vprintf(struct seq_file *m, const char *fmt, va_list args);
void seq_printf(struct seq_file *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void seq_putc(struct seq_file *m, char c);
void __seq_puts(struct seq_file *m, const char *s);
static inline void seq_puts(struct seq_file *m, const char *s) { __seq_puts(m, s); }
int seq_write(struct seq_file *m, const void *data, size_t len);
void seq_pad(struct seq_file *m, char c);
void seq_put_decimal_ull(struct seq_file *m, const char *delim, unsigned long long value);
void seq_put_decimal_ull_width(struct seq_file *m, const char *delim, unsigned long long value, unsigned int width);
void seq_put_decimal_ll(struct seq_file *m, const char *delim, long long value);
void seq_put_hex_ll(struct seq_file *m, const char *delim, unsigned long long value, unsigned int width);
struct list_head *seq_list_start(struct list_head *head, loff_t pos);
struct list_head *seq_list_start_head(struct list_head *head, loff_t pos);
struct list_head *seq_list_next(void *v, struct list_head *head, loff_t *pos);
#define DEFINE_SHOW_ATTRIBUTE(name) \
static int name##_open(struct inode *inode, struct file *file) \
{ return single_open(file, name##_show, inode->i_private); } \
static const struct file_operations name##_fops = { \
    .owner = THIS_MODULE, .open = name##_open, .read = seq_read, \
    .llseek = seq_lseek, .release = single_release, \
}
#define DEFINE_PROC_SHOW_ATTRIBUTE(name) \
static int name##_open(struct inode *inode, struct file *file) \
{ return single_open(file, name##_show, pde_data(inode)); } \
static const struct proc_ops name##_proc_ops = { \
    .proc_open = name##_open, .proc_read = seq_read, \
    .proc_lseek = seq_lseek, .proc_release = single_release, \
}
#endif
