/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/array_size.h>
#include <linux/capability.h>
#include <linux/console.h>
#include <linux/devpts_fs.h>
#include <linux/delay.h>
#include <linux/sched/signal.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/major.h>
#include <linux/file.h>
#include <linux/sprintf.h>
#include "tty.h"

LIST_HEAD(tty_drivers);
DEFINE_MUTEX(tty_mutex);
const struct class tty_class = { .name = "tty" };
EXPORT_SYMBOL_GPL(tty_class);

struct ktermios tty_std_termios = {
    .c_iflag = ICRNL | IXON,
    .c_oflag = OPOST | ONLCR,
    .c_cflag = B38400 | CS8 | CREAD | HUPCL,
    .c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN,
    .c_cc = { [VINTR] = 3, [VQUIT] = 28, [VERASE] = 127, [VKILL] = 21, [VEOF] = 4,
              [VMIN] = 1, [VSTART] = 17, [VSTOP] = 19, [VSUSP] = 26, [VREPRINT] = 18,
              [VDISCARD] = 15, [VWERASE] = 23, [VLNEXT] = 22 },
    .c_ispeed = 38400, .c_ospeed = 38400,
};
EXPORT_SYMBOL(tty_std_termios);

static void tty_driver_release(struct kref *ref)
{
    struct tty_driver *driver = container_of(ref, struct tty_driver, kref);
    if (driver->termios)
        for (unsigned int i = 0; i < driver->num; ++i) kfree(driver->termios[i]);
    kfree(driver->cdevs);
    kfree(driver->ttys);
    kfree(driver->termios);
    kfree(driver->ports);
    kfree(driver);
}

void tty_driver_kref_put(struct tty_driver *driver)
{
    if (driver) kref_put(&driver->kref, tty_driver_release);
}
EXPORT_SYMBOL(tty_driver_kref_put);

struct tty_driver *__tty_alloc_driver(unsigned int lines, struct module *owner, unsigned long flags)
{
    if (!lines || ((flags & TTY_DRIVER_UNNUMBERED_NODE) && lines != 1))
        return ERR_PTR(-EINVAL);
    struct tty_driver *drv = kzalloc(sizeof(*drv), GFP_KERNEL);
    if (!drv) return ERR_PTR(-ENOMEM);
    kref_init(&drv->kref);
    INIT_LIST_HEAD(&drv->tty_drivers);
    drv->owner = owner;
    drv->num = lines;
    drv->flags = flags;
    if (flags & TTY_DRIVER_DEVPTS_MEM) {
        drv->cdevs = kcalloc(1, sizeof(*drv->cdevs), GFP_KERNEL);
        if (!drv->cdevs) { tty_driver_kref_put(drv); return ERR_PTR(-ENOMEM); }
        return drv;
    }
    drv->ttys = kcalloc(lines, sizeof(*drv->ttys), GFP_KERNEL);
    drv->ports = kcalloc(lines, sizeof(*drv->ports), GFP_KERNEL);
    drv->termios = kcalloc(lines, sizeof(*drv->termios), GFP_KERNEL);
    drv->cdevs = kcalloc(lines, sizeof(*drv->cdevs), GFP_KERNEL);
    if (!drv->ttys || !drv->ports || !drv->termios || !drv->cdevs) {
        tty_driver_kref_put(drv);
        return ERR_PTR(-ENOMEM);
    }
    return drv;
}
EXPORT_SYMBOL(__tty_alloc_driver);

static void tty_line_name(struct tty_driver *drv, unsigned int index, char *name, size_t n)
{
    if (drv->flags & TTY_DRIVER_UNNUMBERED_NODE) snprintf(name, n, "%s", drv->name);
    else snprintf(name, n, "%s%u", drv->name, drv->name_base + index);
}

static void tty_release_struct(struct kref *ref)
{
    struct tty_struct *tty = container_of(ref, struct tty_struct, kref);
    if (tty->ops->cleanup) tty->ops->cleanup(tty);
    n_tty_close(tty);
    put_device(tty->dev);
    tty_driver_kref_put(tty->driver);
    kfree(tty);
}

void tty_kref_put(struct tty_struct *tty)
{
    if (tty) kref_put(&tty->kref, tty_release_struct);
}
EXPORT_SYMBOL(tty_kref_put);

int tty_standard_install(struct tty_driver *driver, struct tty_struct *tty)
{
    int i = tty->index;
    if (driver->ttys[i]) return -EBUSY;
    tty->termios = driver->termios[i] ? *driver->termios[i] : driver->init_termios;
    driver->ttys[i] = tty;
    ++tty->count;
    return 0;
}
EXPORT_SYMBOL_GPL(tty_standard_install);

static void do_tty_hangup(struct work_struct *work);

struct tty_struct *alloc_tty_struct(struct tty_driver *drv, int i)
{
    struct tty_struct *tty = kzalloc(sizeof(*tty), GFP_KERNEL);
    if (!tty) return ERR_PTR(-ENOMEM);
    kref_init(&tty->kref);
    INIT_WORK(&tty->hangup_work, do_tty_hangup);
    tty->driver = tty_driver_kref_get(drv);
    tty->ops = drv->ops;
    tty->index = i;
    tty->port = drv->ports ? drv->ports[i] : NULL;
    tty->termios = drv->init_termios;
    spin_lock_init(&tty->ctrl.lock);
    tty->dev = class_find_device_by_devt(&tty_class, tty_devnum(tty));
    tty_line_name(drv, i, tty->name, sizeof(tty->name));
    mutex_init(&tty->atomic_write_lock);
    mutex_init(&tty->legacy_mutex);
    mutex_init(&tty->winsize_mutex);
    spin_lock_init(&tty->flow.lock);
    init_waitqueue_head(&tty->read_wait);
    init_waitqueue_head(&tty->write_wait);
    if (n_tty_open(tty)) { tty_kref_put(tty); return ERR_PTR(-ENOMEM); }
    return tty;
}

struct tty_struct *tty_init_dev(struct tty_driver *drv, int i)
{
    struct tty_struct *tty = alloc_tty_struct(drv, i);
    if (IS_ERR(tty)) return tty;
    int rc = drv->ops->install ? drv->ops->install(drv, tty) : tty_standard_install(drv, tty);
    if (rc) {
        tty_kref_put(tty);
        return ERR_PTR(rc);
    }
    if (tty->port) tty->port->itty = tty;
    return tty;
}

static void tty_last_close(struct tty_struct *tty)
{
    struct tty_driver *drv = tty->driver;
    int index = tty->index;
    tty_clear_session(tty);
    if (tty->ops->shutdown) tty->ops->shutdown(tty);
    if (drv->ttys && drv->ttys[index] == tty) {
        if (!(drv->flags & TTY_DRIVER_RESET_TERMIOS)) {
            if (!drv->termios[index]) drv->termios[index] = kmalloc(sizeof(tty->termios), GFP_KERNEL);
            if (drv->termios[index]) *drv->termios[index] = tty->termios;
        }
        if (tty->ops->remove) tty->ops->remove(drv, tty);
        drv->ttys[index] = NULL;
    }
    if (tty->port) tty->port->itty = NULL;
    tty_kref_put(tty);
}

int tty_alloc_file(struct file *file)
{
    struct tty_file_private *priv = kzalloc(sizeof(*priv), GFP_KERNEL);
    if (!priv) return -ENOMEM;
    INIT_LIST_HEAD(&priv->list);
    priv->file = file;
    file->private_data = priv;
    return 0;
}

void tty_add_file(struct tty_struct *tty, struct file *file)
{
    struct tty_file_private *priv = file->private_data;
    priv->tty = tty;
}

void tty_free_file(struct file *file)
{
    kfree(file->private_data);
    file->private_data = NULL;
}

static struct tty_struct *tty_reopen(struct tty_struct *tty)
{
    if (!tty) return ERR_PTR(-ENXIO);
    if (IS_ERR(tty)) return tty;
    if (test_bit(TTY_HUPPED, &tty->flags)) return ERR_PTR(-EIO);
    if (test_bit(TTY_EXCLUSIVE, &tty->flags) && !capable(CAP_SYS_ADMIN)) return ERR_PTR(-EBUSY);
    ++tty->count;
    return tty;
}

static struct tty_struct *tty_open_by_driver(struct inode *inode, struct file *file)
{
    dev_t dev = inode->i_rdev;
    if (dev == MKDEV(TTYAUX_MAJOR, 0)) {
        struct tty_struct *tty = get_current_tty();
        struct tty_struct *opened = tty_reopen(tty);
        tty_kref_put(tty);
        return opened;
    }
    if (dev == MKDEV(TTYAUX_MAJOR, 1) || dev == MKDEV(TTY_MAJOR, 0)) {
        int index = fg_console;
        struct tty_driver *driver = dev == MKDEV(TTY_MAJOR, 0) ? console_driver : console_device(&index);
        if (!driver || index < 0 || (unsigned int)index >= driver->num)
            return ERR_PTR(-ENODEV);
        struct tty_struct *tty = driver->ttys[index];
        return tty ? tty_reopen(tty) : tty_init_dev(driver, index);
    }
    struct tty_driver *drv;
    list_for_each_entry(drv, &tty_drivers, tty_drivers) {
        unsigned int i = MINOR(dev) - drv->minor_start;
        if (MAJOR(dev) != (unsigned int)drv->major || i >= drv->num ||
            drv->cdevs[(drv->flags & TTY_DRIVER_DEVPTS_MEM) ? 0 : i] != inode->i_cdev) continue;
        struct tty_struct *tty = drv->ops->lookup ? drv->ops->lookup(drv, file, i) : drv->ttys[i];
        if (tty) return tty_reopen(tty);
        if (drv->flags & TTY_DRIVER_DEVPTS_MEM) return ERR_PTR(-EIO);
        return tty_init_dev(drv, i);
    }
    return ERR_PTR(-ENODEV);
}

static void tty_release_struct_pair(struct tty_struct *tty)
{
    struct tty_struct *peer = tty->link;
    if (tty->count || (peer && peer->count)) return;
    if (peer) {
        if (tty->port) cancel_work_sync(&tty->port->buf.work);
        if (peer->port) cancel_work_sync(&peer->port->buf.work);
        tty->link = NULL;
        peer->link = NULL;
        tty_last_close(peer);
    }
    tty_last_close(tty);
}

static int tty_open(struct inode *inode, struct file *filp)
{
    int rc = tty_alloc_file(filp);
    if (rc) return rc;
    mutex_lock(&tty_mutex);
    struct tty_struct *tty = tty_open_by_driver(inode, filp);
    if (IS_ERR(tty)) rc = PTR_ERR(tty);
    else {
        tty_add_file(tty, filp);
        rc = stream_open(inode, filp);
        if (!rc && tty->ops->open) rc = tty->ops->open(tty, filp);
        if (!rc && !(filp->f_flags & O_NOCTTY) && MAJOR(inode->i_rdev) != TTYAUX_MAJOR &&
            inode->i_rdev != MKDEV(TTY_MAJOR, 0) &&
            !(tty->driver->type == TTY_DRIVER_TYPE_PTY && tty->driver->subtype == PTY_TYPE_MASTER))
            tty_open_proc_set_tty(filp, tty);
        if (rc) {
            --tty->count;
            tty_release_struct_pair(tty);
        }
    }
    mutex_unlock(&tty_mutex);
    if (rc) tty_free_file(filp);
    return rc;
}

int tty_release(struct inode *inode, struct file *filp)
{
    (void)inode;
    struct tty_file_private *priv = filp->private_data;
    struct tty_struct *tty = priv->tty;
    mutex_lock(&tty_mutex);
    if (tty->ops->close && (!test_bit(TTY_HUPPED, &tty->flags) ||
                            tty->driver->type == TTY_DRIVER_TYPE_PTY))
        tty->ops->close(tty, filp);
    --tty->count;
    tty_release_struct_pair(tty);
    mutex_unlock(&tty_mutex);
    tty_free_file(filp);
    return 0;
}

void tty_wakeup(struct tty_struct *tty)
{
    wake_up_interruptible_poll(&tty->write_wait, POLLOUT | POLLWRNORM);
}
EXPORT_SYMBOL_GPL(tty_wakeup);

static struct tty_struct *file_tty(struct file *file);
static DEFINE_SPINLOCK(redirect_lock);
static struct file *redirect;
static struct file_operations console_fops;

/* The final fput may re-enter tty_release(). Hangup can hold tty_mutex. */
static void release_redirect(struct work_struct *work)
{
    (void)work;
    struct file *file = NULL;
    spin_lock(&redirect_lock);
    if (redirect && test_bit(TTY_HUPPED, &file_tty(redirect)->flags)) {
        file = redirect;
        redirect = NULL;
    }
    spin_unlock(&redirect_lock);
    if (file) fput(file);
}
static DECLARE_WORK(redirect_work, release_redirect);

void tty_vhangup(struct tty_struct *tty)
{
    if (test_and_set_bit(TTY_HUPPED, &tty->flags)) return;
    schedule_work(&redirect_work);
    tty_hangup_session(tty);
    if (tty->ops->hangup) tty->ops->hangup(tty);
    wake_up_interruptible_all(&tty->read_wait);
    wake_up_interruptible_all(&tty->write_wait);
}

EXPORT_SYMBOL(tty_vhangup);

static void do_tty_hangup(struct work_struct *work)
{
    struct tty_struct *tty = container_of(work, struct tty_struct, hangup_work);
    mutex_lock(&tty_mutex);
    if (tty->count) tty_vhangup(tty);
    mutex_unlock(&tty_mutex);
    tty_kref_put(tty);
}

void tty_hangup(struct tty_struct *tty)
{
    tty_kref_get(tty);
    if (!schedule_work(&tty->hangup_work)) tty_kref_put(tty);
}
EXPORT_SYMBOL(tty_hangup);

static struct tty_struct *file_tty(struct file *file)
{
    return ((struct tty_file_private *)file->private_data)->tty;
}

static ssize_t tty_read(struct kiocb *iocb, struct iov_iter *to)
{
    struct tty_struct *tty = file_tty(iocb->ki_filp);
    if (test_bit(TTY_HUPPED, &tty->flags)) return 0;
    if (tty_io_error(tty)) return -EIO;
    int rc = __tty_check_change(tty, 21);
    if (rc) return rc;
    return n_tty_read(tty, iocb->ki_filp, to);
}

static ssize_t tty_write(struct kiocb *iocb, struct iov_iter *from)
{
    struct tty_struct *tty = file_tty(iocb->ki_filp);
    if (test_bit(TTY_HUPPED, &tty->flags) || tty_io_error(tty) || !tty->ops->write) return -EIO;
    int change = (tty->termios.c_lflag & TOSTOP) ? tty_check_change(tty) : 0;
    if (change) return change;
    if (!mutex_trylock(&tty->atomic_write_lock)) {
        if (iocb->ki_filp->f_flags & O_NONBLOCK) return -EAGAIN;
        int rc = mutex_lock_interruptible(&tty->atomic_write_lock);
        if (rc) return rc;
    }
    ssize_t result = n_tty_write(tty, iocb->ki_filp, from);
    if (result > 0 && tty->ops->flush_chars) tty->ops->flush_chars(tty);
    mutex_unlock(&tty->atomic_write_lock);
    return result;
}

static __poll_t tty_poll(struct file *file, poll_table *wait)
{
    struct tty_struct *tty = file_tty(file);
    if (test_bit(TTY_HUPPED, &tty->flags)) return DEFAULT_POLLMASK | POLLHUP | POLLERR;
    return n_tty_poll(tty, file, wait);
}

static int send_break(struct tty_struct *tty, unsigned int ms)
{
    if (!tty->ops->break_ctl) return 0;
    if (tty->driver->flags & TTY_DRIVER_HARDWARE_BREAK)
        return tty->ops->break_ctl(tty, ms);
    if (mutex_lock_interruptible(&tty->atomic_write_lock)) return -EINTR;
    int rc = tty->ops->break_ctl(tty, -1);
    if (!rc) {
        msleep_interruptible(ms);
        rc = tty->ops->break_ctl(tty, 0);
    } else if (rc == -EOPNOTSUPP) rc = 0;
    mutex_unlock(&tty->atomic_write_lock);
    tty_wakeup(tty);
    return signal_pending(sched_current_task()) ? -EINTR : rc;
}

static int tioccons(struct file *file)
{
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    if (file->f_op == &console_fops) {
        spin_lock(&redirect_lock);
        struct file *old = redirect;
        redirect = NULL;
        spin_unlock(&redirect_lock);
        if (old) fput(old);
        return 0;
    }
    if (file->f_op->write_iter != tty_write) return -ENOTTY;
    if (!(file->f_mode & FMODE_WRITE)) return -EBADF;
    if (!(file->f_mode & FMODE_CAN_WRITE)) return -EINVAL;
    spin_lock(&redirect_lock);
    int rc = redirect ? -EBUSY : 0;
    if (!rc) redirect = get_file(file);
    spin_unlock(&redirect_lock);
    return rc;
}

static long tty_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct tty_struct *tty = file_tty(file);
    if (test_bit(TTY_HUPPED, &tty->flags)) return cmd == TIOCSPGRP ? -ENOTTY : -EIO;
    struct tty_struct *real = tty->driver->type == TTY_DRIVER_TYPE_PTY &&
                              tty->driver->subtype == PTY_TYPE_MASTER ? tty->link : tty;
    if (!real) return -EIO;
    if (cmd == TIOCGPTPEER) return ptm_open_peer(file, tty, arg);
    int rc = tty_jobctrl_ioctl(tty, real, file, cmd, arg);
    if (rc != -ENOIOCTLCMD) return rc;
    switch (cmd) {
    case TIOCCONS: return tioccons(file);
    case TIOCVHANGUP:
        if (!capable(CAP_SYS_ADMIN)) return -EPERM;
        tty_vhangup(tty);
        return 0;
    case TIOCSETD: case TIOCSBRK: case TIOCCBRK: case TCSBRK: case TCSBRKP:
        rc = tty_check_change(tty);
        if (rc) return rc;
        if (cmd != TIOCCBRK) {
            tty_wait_until_sent(tty, 0);
            if (signal_pending(sched_current_task())) return -EINTR;
        }
        if (cmd == TCSBRK) return arg ? 0 : send_break(tty, 250);
        if (cmd == TCSBRKP) return send_break(tty, arg ? arg * 100 : 250);
        if (cmd != TIOCSETD) return tty->ops->break_ctl ?
            tty->ops->break_ctl(tty, cmd == TIOCSBRK ? -1 : 0) : 0;
        break;
    case TCSETS: case TCSETSW: case TCSETSF:
    case TCSETS2: case TCSETSW2: case TCSETSF2: case TCFLSH: case TCXONC:
        rc = tty_check_change(tty);
        if (rc) return rc;
        break;
    }
    switch (cmd) {
    case TIOCGLCKTRMIOS: case TIOCSLCKTRMIOS:
    case TCGETS: case TCGETS2: case TCSETS: case TCSETSW: case TCSETSF:
    case TCSETS2: case TCSETSW2: case TCSETSF2: case TIOCGWINSZ: case TIOCSWINSZ: case TIOCGDEV:
        return tty_mode_ioctl(real, cmd, arg);
    default:
        return tty_mode_ioctl(tty, cmd, arg);
    }
}

const struct file_operations tty_fops = {
    .open = tty_open, .release = tty_release,
    .read_iter = tty_read, .write_iter = tty_write, .poll = tty_poll,
    .unlocked_ioctl = tty_ioctl,
    .splice_read = copy_splice_read, .splice_write = iter_file_splice_write,
};

struct device *tty_register_device_attr(struct tty_driver *driver, unsigned int index,
                        struct device *parent, void *drvdata, const struct attribute_group **groups)
{
    if (index >= driver->num || driver->cdevs[index]) return ERR_PTR(-EINVAL);
    char name[64];
    tty_line_name(driver, index, name, sizeof(name));
    dev_t devt = MKDEV(driver->major, driver->minor_start + index);
    struct cdev *cdev = cdev_alloc();
    if (!cdev) return ERR_PTR(-ENOMEM);
    cdev->ops = &tty_fops;
    cdev->owner = driver->owner;
    int rc = cdev_add(cdev, devt, 1);
    if (rc) { kobject_put(&cdev->kobj); return ERR_PTR(rc); }
    driver->cdevs[index] = cdev;
    struct device *dev = device_create_with_groups(&tty_class, parent, devt, drvdata,
                                                    groups, "%s", name);
    if (IS_ERR(dev)) {
        driver->cdevs[index] = NULL;
        cdev_del(cdev);
    }
    return dev;
}
EXPORT_SYMBOL_GPL(tty_register_device_attr);

struct device *tty_register_device(struct tty_driver *driver, unsigned int index, struct device *parent)
{
    return tty_register_device_attr(driver, index, parent, NULL, NULL);
}
EXPORT_SYMBOL(tty_register_device);

void tty_unregister_device(struct tty_driver *driver, unsigned int index)
{
    if (index >= driver->num || !driver->cdevs[index]) return;
    mutex_lock(&tty_mutex);
    struct tty_struct *tty = driver->ttys[index];
    if (tty) {
        tty_vhangup(tty);
        if (tty->port) tty->port->itty = NULL;
        tty->port = NULL;
        driver->ttys[index] = NULL;
    }
    driver->ports[index] = NULL;
    device_destroy(&tty_class, MKDEV(driver->major, driver->minor_start + index));
    cdev_del(driver->cdevs[index]);
    driver->cdevs[index] = NULL;
    mutex_unlock(&tty_mutex);
}
EXPORT_SYMBOL(tty_unregister_device);

int tty_register_driver(struct tty_driver *drv)
{
    if (!drv || !drv->ops || !drv->name || (drv->flags & TTY_DRIVER_INSTALLED)) return -EINVAL;
    dev_t dev = MKDEV(drv->major, drv->minor_start);
    int rc = drv->major ? register_chrdev_region(dev, drv->num, drv->name) :
                          alloc_chrdev_region(&dev, drv->minor_start, drv->num, drv->name);
    if (rc) return rc;
    drv->major = MAJOR(dev);
    mutex_lock(&tty_mutex);
    list_add_tail(&drv->tty_drivers, &tty_drivers);
    drv->flags |= TTY_DRIVER_INSTALLED;
    mutex_unlock(&tty_mutex);
    if (drv->flags & TTY_DRIVER_DEVPTS_MEM) {
        struct cdev *cdev = cdev_alloc();
        if (!cdev) { tty_unregister_driver(drv); return -ENOMEM; }
        cdev->ops = &tty_fops;
        cdev->owner = drv->owner;
        rc = cdev_add(cdev, dev, drv->num);
        if (rc) {
            kobject_put(&cdev->kobj);
            tty_unregister_driver(drv);
            return rc;
        }
        drv->cdevs[0] = cdev;
    } else if (!(drv->flags & TTY_DRIVER_DYNAMIC_DEV)) {
        for (unsigned int i = 0; i < drv->num; ++i) {
            struct device *line = tty_register_device(drv, i, NULL);
            if (IS_ERR(line)) { tty_unregister_driver(drv); return PTR_ERR(line); }
        }
    }
    return 0;
}
EXPORT_SYMBOL(tty_register_driver);

void tty_unregister_driver(struct tty_driver *drv)
{
    if (!(drv->flags & TTY_DRIVER_INSTALLED)) return;
    mutex_lock(&tty_mutex);
    list_del_init(&drv->tty_drivers);
    drv->flags &= ~TTY_DRIVER_INSTALLED;
    mutex_unlock(&tty_mutex);
    if (drv->flags & TTY_DRIVER_DEVPTS_MEM) {
        if (drv->cdevs[0]) cdev_del(drv->cdevs[0]);
        drv->cdevs[0] = NULL;
    } else for (unsigned int i = 0; i < drv->num; ++i) tty_unregister_device(drv, i);
    unregister_chrdev_region(MKDEV(drv->major, drv->minor_start), drv->num);
}
EXPORT_SYMBOL(tty_unregister_driver);

static int __init tty_class_init(void)
{
    return class_register(&tty_class);
}
postcore_initcall(tty_class_init);

void tty_default_fops(struct file_operations *fops)
{
    *fops = tty_fops;
}
EXPORT_SYMBOL(tty_default_fops);

int tty_register_auxiliary(dev_t dev, const char *name, const struct file_operations *ops,
                           const struct attribute_group **groups, struct device **result)
{
    int rc = register_chrdev_region(dev, 1, name);
    if (rc) return rc;
    struct cdev *cdev = cdev_alloc();
    if (!cdev) { rc = -ENOMEM; goto release; }
    cdev->ops = ops;
    cdev->owner = ops->owner;
    rc = cdev_add(cdev, dev, 1);
    if (rc) { kobject_put(&cdev->kobj); goto release; }
    struct device *line = device_create_with_groups(&tty_class, NULL, dev, NULL,
                                                    groups, "%s", name);
    if (!IS_ERR(line)) {
        if (result) *result = line;
        return 0;
    }
    rc = PTR_ERR(line);
    cdev_del(cdev);
release:
    unregister_chrdev_region(dev, 1);
    return rc;
}

static ssize_t redirected_tty_write(struct kiocb *iocb, struct iov_iter *from)
{
    spin_lock(&redirect_lock);
    struct file *file = redirect ? get_file(redirect) : NULL;
    spin_unlock(&redirect_lock);
    if (!file) return tty_write(iocb, from);
    ssize_t rc = vfs_iter_write(file, from, &file->f_pos, 0);
    fput(file);
    return rc;
}

static struct device *consdev;

static ssize_t active_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct console *list[16], *con;
    int n = 0, len = 0;
    (void)dev;
    (void)attr;

    console_list_lock();
    for_each_console(con) {
        if (con->device && con->write && (con->flags & CON_ENABLED))
            list[n++] = con;
        if (n == ARRAY_SIZE(list)) break;
    }
    while (n) {
        char name[64];
        con = list[--n];
        int index = con->index;
        struct tty_driver *driver = con->device(con, &index);
        if (driver && (driver->major != TTY_MAJOR || con->index > 0))
            tty_line_name(driver, index, name, sizeof(name));
        else
            snprintf(name, sizeof(name), "%s%d", con->name, con->index);
        len += sysfs_emit_at(buf, len, "%s%c", name, n ? ' ' : '\n');
    }
    console_list_unlock();
    return len;
}
static DEVICE_ATTR_RO(active);
static struct attribute *cons_dev_attrs[] = { &dev_attr_active.attr, NULL };
ATTRIBUTE_GROUPS(cons_dev);

void console_sysfs_notify(void)
{
    if (consdev) sysfs_notify(&consdev->kobj, NULL, "active");
}

static int __init tty_init(void)
{
    int rc = tty_register_auxiliary(MKDEV(TTYAUX_MAJOR, 0), "tty", &tty_fops, NULL, NULL);
    if (rc) return rc;
    tty_default_fops(&console_fops);
    console_fops.write_iter = redirected_tty_write;
    return tty_register_auxiliary(MKDEV(TTYAUX_MAJOR, 1), "console", &console_fops,
                                  cons_dev_groups, &consdev);
}
device_initcall(tty_init);
