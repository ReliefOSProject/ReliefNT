/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/kmsg_dump.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <reliefnt/sched.h>
#include <reliefnt/kmsg.h>
#include <linux/rculist.h>
#include <linux/spinlock.h>

static LIST_HEAD(dumpers);
static DEFINE_SPINLOCK(dumpers_lock);

int kmsg_dump_register(struct kmsg_dumper *dumper)
{
    if (!dumper || !dumper->dump) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&dumpers_lock, flags);
    int ret = dumper->registered ? -EBUSY : 0;
    if (!ret) {
        dumper->registered = true;
        list_add_tail_rcu(&dumper->list, &dumpers);
    }
    spin_unlock_irqrestore(&dumpers_lock, flags);
    return ret;
}
EXPORT_SYMBOL_GPL(kmsg_dump_register);

int kmsg_dump_unregister(struct kmsg_dumper *dumper)
{
    if (!dumper) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&dumpers_lock, flags);
    int ret = dumper->registered ? 0 : -EINVAL;
    if (!ret) {
        list_del_rcu(&dumper->list);
        dumper->registered = false;
    }
    spin_unlock_irqrestore(&dumpers_lock, flags);
    if (!ret) synchronize_rcu();
    return ret;
}
EXPORT_SYMBOL_GPL(kmsg_dump_unregister);

/** @brief Dispatch crash output without allocating or taking the registration lock. */
void kmsg_dump_desc(enum kmsg_dump_reason reason, const char *desc)
{
    struct kmsg_dump_detail detail = { .reason = reason, .description = desc };
    struct kmsg_dumper *dumper;
    rcu_read_lock();
    list_for_each_entry_rcu(dumper, &dumpers, list) {
        enum kmsg_dump_reason limit = dumper->max_reason ?: KMSG_DUMP_OOPS;
        if (reason <= limit) dumper->dump(dumper, &detail);
    }
    rcu_read_unlock();
}

/* A reader consumes complete records independently of all other opens. */
extern wait_queue_head_t log_wait;
struct devkmsg_user {
    uint64_t seq;
    uint64_t write_limit;
    struct mutex lock;
    char buffer[4 * KMSG_MESSAGE_MAX + 65];
};

static int devkmsg_open(struct inode *inode, struct file *file)
{
    (void)inode;
    if (!kmsg_open_enabled()) return -EPERM;
    if ((file->f_flags & O_ACCMODE) != O_WRONLY && printk_dmesg_restricted() &&
        !task_ns_capable(sched_current_task(), NULL, CAP_SYSLOG))
        return -EPERM;
    struct devkmsg_user *user = kzalloc(sizeof(*user), GFP_KERNEL);
    if (!user)
        return -ENOMEM;
    mutex_init(&user->lock);
    user->seq = kmsg_first_sequence();
    file->private_data = user;
    return 0;
}

static int devkmsg_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct devkmsg_user *user = file->private_data;
    mutex_destroy(&user->lock);
    kfree(user);
    return 0;
}

static ssize_t devkmsg_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    struct devkmsg_user *user = file->private_data;
    for (;;) {
        mutex_lock(&user->lock);
        int rc = kmsg_read_record(&user->seq, user->buffer, sizeof(user->buffer));
        if (rc > 0) {
            if (count < (size_t)rc)
                rc = -EINVAL;
            else if (copy_to_user(buf, user->buffer, rc))
                rc = -EFAULT;
        }
        mutex_unlock(&user->lock);
        if (rc != -EAGAIN || (file->f_flags & O_NONBLOCK))
            return rc;
        rc = wait_event_interruptible(log_wait, kmsg_readiness(user->seq));
        if (rc)
            return rc;
    }
}

static ssize_t devkmsg_write(struct kiocb *iocb, struct iov_iter *from)
{
    struct devkmsg_user *user = iocb->ki_filp->private_data;
    char text[KMSG_MESSAGE_MAX];
    size_t n = iov_iter_count(from);
    if (n > sizeof(text))
        return -EINVAL;
    if (!copy_from_iter_full(text, n, from))
        return -EFAULT;
    return kmsg_write_record(text, n, &user->write_limit);
}

static loff_t devkmsg_llseek(struct file *file, loff_t offset, int whence)
{
    if (offset)
        return -ESPIPE;
    struct devkmsg_user *user = file->private_data;
    mutex_lock(&user->lock);
    int rc = 0;
    switch (whence) {
    case SEEK_SET: user->seq = kmsg_first_sequence(); break;
    case SEEK_END: user->seq = kmsg_next_sequence(); break;
    case SEEK_DATA: user->seq = kmsg_clear_sequence(); break;
    default: rc = -EINVAL; break;
    }
    mutex_unlock(&user->lock);
    return rc;
}

static __poll_t devkmsg_poll(struct file *file, poll_table *wait)
{
    struct devkmsg_user *user = file->private_data;
    poll_wait(file, &log_wait, wait);
    return kmsg_readiness(user->seq);
}

const struct file_operations kmsg_fops = {
    .open = devkmsg_open,
    .release = devkmsg_release,
    .read = devkmsg_read,
    .write_iter = devkmsg_write,
    .llseek = devkmsg_llseek,
    .poll = devkmsg_poll,
};
