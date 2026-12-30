/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/init.h>
#include <linux/major.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/uaccess.h>
#include <linux/devpts_fs.h>
#include <reliefnt/mount.h>
#include <reliefnt/syscall_internal.h>
#include "tty.h"

static struct tty_driver *ptm_driver, *pts_driver;
static struct file_operations ptmx_fops;

/* The slave number belongs to a devpts superblock. Two mounts can each have
 * a pts/0, so the inode's retained session selects the endpoint. */
static struct tty_struct *pts_unix98_lookup(struct tty_driver *driver, struct file *file, int idx)
{
    (void)driver;
    struct tty_struct *tty = devpts_get_priv(task_file_from_filp(file)->filp.f_path.dentry);
    if (!tty || tty->index != idx || !tty->link || !tty->link->count)
        return ERR_PTR(-EIO);
    return tty;
}

static struct tty_struct *ptm_unix98_lookup(struct tty_driver *drv, struct file *file, int idx)
{
    (void)drv; (void)file; (void)idx;
    return ERR_PTR(-EIO);
}

static int pty_common_install(struct tty_driver *drv, struct tty_struct *tty)
{
    struct tty_struct *peer = alloc_tty_struct(drv->other, tty->index);
    if (IS_ERR(peer)) return PTR_ERR(peer);
    struct tty_port *port = kzalloc(sizeof(*port), GFP_KERNEL);
    struct tty_port *other = kzalloc(sizeof(*other), GFP_KERNEL);
    if (!port || !other) {
        kfree(port);
        kfree(other);
        tty_kref_put(peer);
        return -ENOMEM;
    }
    tty_port_init(port);
    tty_port_init(other);
    tty_buffer_set_limit(port, 8192);
    tty_buffer_set_limit(other, 8192);
    tty->link = peer;
    peer->link = tty;
    tty->port = port;
    peer->port = other;
    port->itty = tty;
    other->itty = peer;
    tty_port_tty_set(port, tty);
    tty_port_tty_set(other, peer);
    tty->count = 1;
    set_bit(TTY_PTY_LOCK, &tty->flags);
    return 0;
}

static void pty_shutdown(struct tty_struct *tty)
{
    if (tty->driver == ptm_driver && tty->driver_data) {
        struct pts_fs_info *fsi = tty->driver_data;
        devpts_kill_index(fsi, tty->index);
        devpts_release(fsi);
        tty->driver_data = NULL;
    }
    if (!tty->port) return;
    tty_port_tty_set(tty->port, NULL);
    tty_port_destroy(tty->port);
    kfree(tty->port);
    tty->port = NULL;
}

static int pty_open(struct tty_struct *tty, struct file *file)
{
    (void)file;
    struct tty_struct *link = tty->link;
    if (!link || !link->count || test_bit(TTY_PTY_LOCK, &link->flags) ||
        test_bit(TTY_OTHER_CLOSED, &tty->flags)) return -EIO;
    clear_bit(TTY_OTHER_CLOSED, &link->flags);
    return 0;
}

static void pty_close(struct tty_struct *tty, struct file *file)
{
    (void)file;
    struct tty_struct *peer = tty->link;
    if (tty->count != 1 || !peer) return;
    tty_buffer_flush_work(peer->port);
    set_bit(TTY_OTHER_CLOSED, &peer->flags);
    wake_up_interruptible_all(&peer->read_wait);
    wake_up_interruptible_all(&peer->write_wait);
    if (tty->driver == ptm_driver) {
        if (peer->driver_data) {
            devpts_pty_kill(peer->driver_data);
            peer->driver_data = NULL;
        }
        tty_vhangup(peer);
    }
}

static ssize_t pty_write(struct tty_struct *tty, const u8 *buf, size_t count)
{
    if (tty->flow.stopped || tty->flow.tco_stopped || !tty->link) return 0;
    struct tty_port *to = tty->link->port;
    size_t written = tty_insert_flip_string(to, buf, count);
    if (written) tty_flip_buffer_push(to);
    return written;
}

static unsigned int pty_write_room(struct tty_struct *tty)
{
    if (!tty->link || tty->flow.stopped || tty->flow.tco_stopped) return 0;
    return tty_buffer_space_avail(tty->link->port);
}

void pty_packet_event(struct tty_struct *tty, u8 set, u8 clear)
{
    if (!tty->link || !tty->link->ctrl.packet) return;
    unsigned long flags;
    spin_lock_irqsave(&tty->ctrl.lock, flags);
    tty->ctrl.pktstatus = (tty->ctrl.pktstatus & ~clear) | set;
    spin_unlock_irqrestore(&tty->ctrl.lock, flags);
    wake_up_interruptible_poll(&tty->link->read_wait, POLLIN | POLLRDNORM | POLLPRI);
}

static void pty_stop(struct tty_struct *tty)
{
    pty_packet_event(tty, TIOCPKT_STOP, TIOCPKT_START);
}

static void pty_start(struct tty_struct *tty)
{
    pty_packet_event(tty, TIOCPKT_START, TIOCPKT_STOP);
    tty_wakeup(tty);
}

static void pty_flush_buffer(struct tty_struct *tty)
{
    if (tty->link) tty_buffer_flush(tty->link->port);
    pty_packet_event(tty, TIOCPKT_FLUSHWRITE, 0);
}

static bool pty_standard_flow(const struct ktermios *term)
{
    return (term->c_iflag & IXON) && term->c_cc[VSTOP] == 19 && term->c_cc[VSTART] == 17;
}

static void pty_set_termios(struct tty_struct *tty, const struct ktermios *old)
{
    tty->termios.c_cflag &= ~(CSIZE | PARENB);
    tty->termios.c_cflag |= CS8 | CREAD;
    bool flow = pty_standard_flow(&tty->termios);
    if (flow != pty_standard_flow(old))
        pty_packet_event(tty, flow ? TIOCPKT_DOSTOP : TIOCPKT_NOSTOP,
                          TIOCPKT_DOSTOP | TIOCPKT_NOSTOP);
    if ((tty->termios.c_lflag | old->c_lflag) & EXTPROC) pty_packet_event(tty, TIOCPKT_IOCTL, 0);
}

static int pty_unix98_ioctl(struct tty_struct *tty, unsigned int cmd, unsigned long arg)
{
    int __user *ptr = (int __user *)arg;
    int value;
    switch (cmd) {
    case TIOCGPTN:
        return put_user(tty->index, (unsigned int __user *)arg);
    case TIOCGPTLCK:
        return put_user(test_bit(TTY_PTY_LOCK, &tty->flags), ptr);
    case TIOCSPTLCK:
        if (get_user(value, ptr)) return -EFAULT;
        if (value) set_bit(TTY_PTY_LOCK, &tty->flags);
        else clear_bit(TTY_PTY_LOCK, &tty->flags);
        return 0;
    case TIOCGPKT:
        return put_user(tty->ctrl.packet, ptr);
    case TIOCPKT:
        if (get_user(value, ptr)) return -EFAULT;
        if (value && !tty->ctrl.packet) tty->link->ctrl.pktstatus = 0;
        tty->ctrl.packet = !!value;
        return 0;
    case TIOCSIG:
        if (arg != 2 && arg != 3 && arg != 20) return -EINVAL;
        tty_signal(tty->link, arg);
        return 0;
    default: return -ENOTTY;
    }
}

static const struct tty_operations ptm_unix98_ops = {
    .lookup = ptm_unix98_lookup, .install = pty_common_install, .shutdown = pty_shutdown,
    .close = pty_close, .write = pty_write, .write_room = pty_write_room,
    .ioctl = pty_unix98_ioctl, .flush_buffer = pty_flush_buffer, .resize = tty_do_resize,
};

static const struct tty_operations pty_unix98_ops = {
    .lookup = pts_unix98_lookup, .shutdown = pty_shutdown,
    .open = pty_open, .close = pty_close, .write = pty_write, .write_room = pty_write_room,
    .set_termios = pty_set_termios, .stop = pty_stop, .start = pty_start,
    .flush_buffer = pty_flush_buffer, .resize = tty_do_resize,
};

static int ptmx_open(struct inode *inode, struct file *file)
{
    int rc = tty_alloc_file(file);
    if (rc) return rc;
    struct pts_fs_info *fsi = devpts_acquire(file);
    if (IS_ERR(fsi)) { rc = PTR_ERR(fsi); goto fail; }
    int index = devpts_new_index(fsi);
    if (index < 0) { rc = index; goto release; }

    mutex_lock(&tty_mutex);
    struct tty_struct *tty = tty_init_dev(ptm_driver, index);
    if (IS_ERR(tty)) {
        mutex_unlock(&tty_mutex);
        devpts_kill_index(fsi, index);
        rc = PTR_ERR(tty);
        goto release;
    }
    tty->driver_data = fsi;
    tty_add_file(tty, file);
    struct dentry *dentry = devpts_pty_new(fsi, index, tty->link);
    if (!IS_ERR(dentry)) tty->link->driver_data = dentry;
    mutex_unlock(&tty_mutex);
    if (IS_ERR(dentry)) {
        tty_release(inode, file);
        return PTR_ERR(dentry);
    }
    return stream_open(inode, file);
release:
    devpts_release(fsi);
fail:
    tty_free_file(file);
    return rc;
}

static int __init unix98_pty_init(void)
{
    unsigned long flags = TTY_DRIVER_REAL_RAW | TTY_DRIVER_RESET_TERMIOS |
                          TTY_DRIVER_DYNAMIC_DEV | TTY_DRIVER_DEVPTS_MEM | TTY_DRIVER_DYNAMIC_ALLOC;
    struct tty_driver *master = tty_alloc_driver(MINORMASK + 1, flags);
    if (IS_ERR(master)) return PTR_ERR(master);
    struct tty_driver *slave = tty_alloc_driver(MINORMASK + 1, flags);
    if (IS_ERR(slave)) { tty_driver_kref_put(master); return PTR_ERR(slave); }
    master->driver_name = "pty_master";
    master->name = "ptm";
    master->major = UNIX98_PTY_MASTER_MAJOR;
    master->type = TTY_DRIVER_TYPE_PTY;
    master->subtype = PTY_TYPE_MASTER;
    master->init_termios = tty_std_termios;
    master->init_termios.c_iflag = master->init_termios.c_oflag = master->init_termios.c_lflag = 0;
    master->init_termios.c_cflag = B38400 | CS8 | CREAD;
    master->other = slave;
    tty_set_operations(master, &ptm_unix98_ops);
    slave->driver_name = "pty_slave";
    slave->name = "pts";
    slave->major = UNIX98_PTY_SLAVE_MAJOR;
    slave->type = TTY_DRIVER_TYPE_PTY;
    slave->subtype = PTY_TYPE_SLAVE;
    slave->init_termios = tty_std_termios;
    slave->init_termios.c_cflag = B38400 | CS8 | CREAD;
    slave->other = master;
    tty_set_operations(slave, &pty_unix98_ops);
    int rc = tty_register_driver(master);
    if (rc) goto fail;
    rc = tty_register_driver(slave);
    if (rc) goto unregister_master;
    ptm_driver = master;
    pts_driver = slave;
    tty_default_fops(&ptmx_fops);
    ptmx_fops.open = ptmx_open;
    rc = tty_register_auxiliary(MKDEV(TTYAUX_MAJOR, 2), "ptmx", &ptmx_fops, NULL, NULL);
    if (!rc) return 0;
    ptm_driver = pts_driver = NULL;
    tty_unregister_driver(slave);
unregister_master:
    tty_unregister_driver(master);
fail:
    tty_driver_kref_put(slave);
    tty_driver_kref_put(master);
    return rc;
}
device_initcall(unix98_pty_init);

int ptm_open_peer(struct file *master, struct tty_struct *tty, int flags)
{
    if (tty->driver != ptm_driver || !tty->link) return -EIO;
    if ((flags & O_ACCMODE) == O_ACCMODE || (flags & ~(O_ACCMODE | O_NOCTTY | O_CLOEXEC |
                                                        O_NONBLOCK | O_LARGEFILE))) return -EINVAL;
    struct task_struct *task = sched_current_task();
    struct dentry *dentry = tty->link->driver_data;
    if (!dentry || devpts_get_priv(dentry) != tty->link) return -EIO;
    struct vfsmount *mnt = devpts_mntget(master, tty->driver_data);
    if (IS_ERR(mnt)) return PTR_ERR(mnt);
    struct path slave = { .mnt = mnt, .dentry = dentry };
    char name[32];
    snprintf(name, sizeof(name), "/dev/pts/%d", tty->index);
    int rc = task_open_device_path(task, &slave, flags, name);
    mntput(mnt);
    return rc;
}
