/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/capability.h>
#include <linux/jiffies.h>
#include <linux/uaccess.h>
#include "tty.h"

unsigned int tty_write_room(struct tty_struct *tty)
{
    return tty->ops->write_room ? tty->ops->write_room(tty) : 2048;
}
EXPORT_SYMBOL(tty_write_room);

unsigned int tty_chars_in_buffer(struct tty_struct *tty)
{
    return tty->ops->chars_in_buffer ? tty->ops->chars_in_buffer(tty) : 0;
}
EXPORT_SYMBOL(tty_chars_in_buffer);

void tty_driver_flush_buffer(struct tty_struct *tty)
{
    if (tty->ops->flush_buffer) tty->ops->flush_buffer(tty);
}
EXPORT_SYMBOL(tty_driver_flush_buffer);

void tty_wait_until_sent(struct tty_struct *tty, long timeout)
{
    if (tty_chars_in_buffer(tty)) {
        long result = wait_event_interruptible_timeout(tty->write_wait,
            !tty_chars_in_buffer(tty) || test_bit(TTY_HUPPED, &tty->flags),
            timeout ? timeout : MAX_JIFFY_OFFSET);
        if (result <= 0) return;
        if (timeout) timeout = result;
    }
    if (tty->ops->wait_until_sent) tty->ops->wait_until_sent(tty, timeout);
}
EXPORT_SYMBOL(tty_wait_until_sent);

int tty_set_termios(struct tty_struct *tty, struct ktermios *new_termios)
{
    mutex_lock(&tty->legacy_mutex);
    struct ktermios old = tty->termios;
    tty->termios = *new_termios;
    const struct ktermios *mask = &tty->termios_locked;
    tty->termios.c_iflag ^= (tty->termios.c_iflag ^ old.c_iflag) & mask->c_iflag;
    tty->termios.c_oflag ^= (tty->termios.c_oflag ^ old.c_oflag) & mask->c_oflag;
    tty->termios.c_cflag ^= (tty->termios.c_cflag ^ old.c_cflag) & mask->c_cflag;
    tty->termios.c_lflag ^= (tty->termios.c_lflag ^ old.c_lflag) & mask->c_lflag;
    for (unsigned int i = 0; i < NCCS; ++i)
        if (mask->c_cc[i]) tty->termios.c_cc[i] = old.c_cc[i];
    tty->termios.c_line = old.c_line;
    tty->termios.c_ospeed = tty_termios_baud_rate(&tty->termios);
    tty->termios.c_ispeed = tty_termios_input_baud_rate(&tty->termios);
    if (tty->ops->set_termios) tty->ops->set_termios(tty, &old);
    n_tty_set_termios(tty, &old);
    mutex_unlock(&tty->legacy_mutex);
    return 0;
}
EXPORT_SYMBOL_GPL(tty_set_termios);

static int set_termios(struct tty_struct *tty, unsigned int cmd, void __user *arg)
{
    struct ktermios term = tty->termios;
    size_t n = cmd == TCSETS || cmd == TCSETSW || cmd == TCSETSF ?
               sizeof(struct termios) : sizeof(struct termios2);
    if (copy_from_user(&term, arg, n)) return -EFAULT;
    if (cmd != TCSETS && cmd != TCSETS2) tty_wait_until_sent(tty, 0);
    if (cmd == TCSETSF || cmd == TCSETSF2) n_tty_flush_buffer(tty);
    return tty_set_termios(tty, &term);
}

static int tty_flush(struct tty_struct *tty, unsigned int which)
{
    if (which > TCIOFLUSH) return -EINVAL;
    if (which != TCOFLUSH) {
        if (tty->port) tty_buffer_flush(tty->port);
        n_tty_flush_buffer(tty);
    }
    if (which != TCIFLUSH) tty_driver_flush_buffer(tty);
    return 0;
}

static int tty_flow(struct tty_struct *tty, unsigned int cmd)
{
    switch (cmd) {
    case TCOOFF:
        tty->flow.tco_stopped = true;
        if (tty->ops->stop) tty->ops->stop(tty);
        return 0;
    case TCOON:
        tty->flow.tco_stopped = false;
        if (!tty->flow.stopped && tty->ops->start) tty->ops->start(tty);
        tty_wakeup(tty);
        return 0;
    case TCIOFF:
    case TCION: {
        u8 ch = cmd == TCIOFF ? STOP_CHAR(tty) : START_CHAR(tty);
        if (ch && tty->ops->send_xchar) tty->ops->send_xchar(tty, ch);
        else if (ch && tty->ops->write) {
            ssize_t written = tty->ops->write(tty, &ch, 1);
            if (written > 0 && tty->ops->flush_chars) tty->ops->flush_chars(tty);
            return written < 0 ? -EIO : 0;
        }
        return 0;
    }
    default: return -EINVAL;
    }
}

long tty_mode_ioctl(struct tty_struct *tty, unsigned int cmd, unsigned long arg)
{
    void __user *ptr = (void __user *)arg;
    unsigned int val;
    int rc;
    switch (cmd) {
    case TIOCGLCKTRMIOS: {
        mutex_lock(&tty->legacy_mutex);
        struct ktermios mask = tty->termios_locked;
        mutex_unlock(&tty->legacy_mutex);
        return copy_to_user(ptr, &mask, sizeof(struct termios)) ? -EFAULT : 0;
    }
    case TIOCSLCKTRMIOS: {
        struct ktermios mask = {0};
        if (!capable(CAP_SYS_ADMIN)) return -EPERM;
        if (copy_from_user(&mask, ptr, sizeof(struct termios))) return -EFAULT;
        mutex_lock(&tty->legacy_mutex);
        tty->termios_locked = mask;
        mutex_unlock(&tty->legacy_mutex);
        return 0;
    }
    case TCGETS:
    case TCGETS2:
        return copy_to_user(ptr, &tty->termios, cmd == TCGETS ?
                             sizeof(struct termios) : sizeof(struct termios2)) ? -EFAULT : 0;
    case TCSETS: case TCSETSW: case TCSETSF:
    case TCSETS2: case TCSETSW2: case TCSETSF2:
        return set_termios(tty, cmd, ptr);
    case TCFLSH: return tty_flush(tty, arg);
    case TCXONC: return tty_flow(tty, arg);
    case TIOCOUTQ: return put_user(tty_chars_in_buffer(tty), (int __user *)ptr);
    case FIONREAD: return put_user(n_tty_chars_in_buffer(tty), (int __user *)ptr);
    case TIOCGDEV: return put_user(new_encode_dev(tty_devnum(tty)), (unsigned int __user *)ptr);
    case TIOCEXCL: set_bit(TTY_EXCLUSIVE, &tty->flags); return 0;
    case TIOCNXCL: clear_bit(TTY_EXCLUSIVE, &tty->flags); return 0;
    case TIOCGEXCL: return put_user(test_bit(TTY_EXCLUSIVE, &tty->flags), (int __user *)ptr);
    case TIOCGETD: return put_user(tty->termios.c_line, (int __user *)ptr);
    case TIOCSETD:
        if (get_user(val, (unsigned int __user *)ptr)) return -EFAULT;
        if (val != N_TTY) return -EINVAL;
        if (tty->ops->set_ldisc) tty->ops->set_ldisc(tty);
        return 0;
    case TIOCGWINSZ:
        return copy_to_user(ptr, &tty->winsize, sizeof(tty->winsize)) ? -EFAULT : 0;
    case TIOCSWINSZ: {
        struct winsize size;
        if (copy_from_user(&size, ptr, sizeof(size))) return -EFAULT;
        if (tty->ops->resize) return tty->ops->resize(tty, &size);
        mutex_lock(&tty->winsize_mutex);
        tty->winsize = size;
        mutex_unlock(&tty->winsize_mutex);
        return 0;
    }
    case TIOCMGET:
        if (!tty->ops->tiocmget) return -ENOTTY;
        rc = tty->ops->tiocmget(tty);
        if (rc < 0) return rc;
        return put_user(rc, (int __user *)ptr);
    case TIOCMBIS: case TIOCMBIC: case TIOCMSET: {
        if (!tty->ops->tiocmset) return -ENOTTY;
        if (get_user(val, (unsigned int __user *)ptr)) return -EFAULT;
        unsigned int mask = TIOCM_RTS | TIOCM_DTR | TIOCM_OUT1 | TIOCM_OUT2 | TIOCM_LOOP;
        unsigned int set = cmd == TIOCMBIC ? 0 : val;
        unsigned int clear = cmd == TIOCMBIS ? 0 : cmd == TIOCMSET ? ~val : val;
        return tty->ops->tiocmset(tty, set & mask, clear & mask);
    }
    case TIOCGICOUNT: {
        struct serial_icounter_struct counts = {0};
        if (!tty->ops->get_icount) return -ENOTTY;
        rc = tty->ops->get_icount(tty, &counts);
        if (rc) return rc;
        return copy_to_user(ptr, &counts, sizeof(counts)) ? -EFAULT : 0;
    }
    case TIOCGSERIAL: case TIOCSSERIAL: {
        struct serial_struct serial = {0};
        if (cmd == TIOCSSERIAL) {
            if (!tty->ops->set_serial) return -ENOTTY;
            if (copy_from_user(&serial, ptr, sizeof(serial))) return -EFAULT;
            return tty->ops->set_serial(tty, &serial);
        }
        if (!tty->ops->get_serial) return -ENOTTY;
        rc = tty->ops->get_serial(tty, &serial);
        if (rc) return rc;
        return copy_to_user(ptr, &serial, sizeof(serial)) ? -EFAULT : 0;
    }
    default:
        return tty->ops->ioctl ? tty->ops->ioctl(tty, cmd, arg) : -ENOTTY;
    }
}
