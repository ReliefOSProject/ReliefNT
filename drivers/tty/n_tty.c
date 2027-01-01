/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/jiffies.h>
#include "tty.h"

#define N_TTY_BUF_SIZE 4096
#define MASK(i) ((i) & (N_TTY_BUF_SIZE - 1))

struct n_tty_data {
    size_t read_head, canon_head, read_tail;
    struct mutex atomic_read_lock, output_lock;
    spinlock_t read_lock;
    bool lnext;
    unsigned int column;
    u8 widths[N_TTY_BUF_SIZE];
    unsigned long read_flags[BITS_TO_LONGS(N_TTY_BUF_SIZE)];
    u8 read_buf[N_TTY_BUF_SIZE];
};

int n_tty_open(struct tty_struct *tty)
{
    struct n_tty_data *ldata = kzalloc(sizeof(*ldata), GFP_KERNEL);
    if (!ldata) return -ENOMEM;
    mutex_init(&ldata->atomic_read_lock);
    mutex_init(&ldata->output_lock);
    spin_lock_init(&ldata->read_lock);
    tty->disc_data = ldata;
    tty->receive_room = N_TTY_BUF_SIZE - 1;
    return 0;
}

void n_tty_close(struct tty_struct *tty)
{
    kfree(tty->disc_data);
    tty->disc_data = NULL;
}

static bool canonical(struct tty_struct *tty)
{
    return L_ICANON(tty) && !(tty->termios.c_lflag & EXTPROC);
}

void n_tty_flush_buffer(struct tty_struct *tty)
{
    struct n_tty_data *ldata = tty->disc_data;
    unsigned long flags;
    spin_lock_irqsave(&ldata->read_lock, flags);
    ldata->read_head = ldata->read_tail = ldata->canon_head = 0;
    ldata->lnext = false;
    __builtin_memset(ldata->read_flags, 0, sizeof(ldata->read_flags));
    spin_unlock_irqrestore(&ldata->read_lock, flags);
    if (tty->link) {
        pty_packet_event(tty, TIOCPKT_FLUSHREAD, 0);
        tty_wakeup(tty->link);
    }
}

static size_t readable(struct tty_struct *tty)
{
    struct n_tty_data *ldata = tty->disc_data;
    size_t head = canonical(tty) && !test_bit(TTY_OTHER_CLOSED, &tty->flags)
        ? ldata->canon_head : ldata->read_head;
    return head - ldata->read_tail;
}

unsigned int n_tty_chars_in_buffer(struct tty_struct *tty)
{
    tty_buffer_flush_work(tty->port);
    struct n_tty_data *ldata = tty->disc_data;
    unsigned long flags;
    spin_lock_irqsave(&ldata->read_lock, flags);
    size_t n = readable(tty);
    if (canonical(tty)) {
        for (size_t pos = ldata->read_tail; pos != ldata->canon_head; ++pos)
            if (test_bit(MASK(pos), ldata->read_flags) && !ldata->read_buf[MASK(pos)]) --n;
    }
    spin_unlock_irqrestore(&ldata->read_lock, flags);
    return n;
}

static bool is_continuation(struct tty_struct *tty, u8 c)
{
    return (tty->termios.c_iflag & IUTF8) && (c & 0xc0) == 0x80;
}

/* Process a complete output character only if its expansion fits. The
 * return value counts source characters, not the driver's output bytes. */
static int output_char(struct tty_struct *tty, u8 c)
{
    struct n_tty_data *ldata = tty->disc_data;
    tcflag_t oflag = tty->termios.c_oflag;
    unsigned int col = ldata->column;
    u8 bytes[8] = {c};
    unsigned int n = 1;
    if (oflag & OPOST) {
        switch (c) {
        case '\n':
            if (oflag & ONLCR) { bytes[0] = '\r'; bytes[1] = '\n'; n = 2; }
            if (oflag & (ONLCR | ONLRET)) col = 0;
            break;
        case '\r':
            if ((oflag & ONOCR) && !col) return 1;
            if (oflag & OCRNL) {
                bytes[0] = '\n';
                if (oflag & ONLRET) col = 0;
            } else col = 0;
            break;
        case '\t': {
            unsigned int spaces = 8 - (col & 7);
            if ((oflag & TABDLY) == TAB3) {
                n = spaces;
                __builtin_memset(bytes, ' ', spaces);
            }
            col += spaces;
            break;
        }
        case '\b': if (col) --col; break;
        default:
            if ((oflag & OLCUC) && c >= 'a' && c <= 'z') bytes[0] = c - 'a' + 'A';
            if (c >= 32 && c != 127 && !is_continuation(tty, c)) ++col;
            break;
        }
    }
    if (tty_write_room(tty) < n) return 0;
    ssize_t rc = tty->ops->write(tty, bytes, n);
    if (rc < 0) return rc;
    if ((unsigned int)rc != n) return 0;
    ldata->column = col;
    return 1;
}

static void echo_char(struct tty_struct *tty, u8 c, bool erased)
{
    if (!tty->ops->write || (!L_ECHO(tty) && !(c == '\n' && (tty->termios.c_lflag & ECHONL))))
        return;
    struct n_tty_data *ldata = tty->disc_data;
    mutex_lock(&ldata->output_lock);
    if (erased && (tty->termios.c_lflag & ECHOE)) {
        if (tty->ops->write(tty, (const u8 *)"\b \b", 3) == 3 && ldata->column)
            --ldata->column;
    }
    else if ((tty->termios.c_lflag & ECHOCTL) && c != '\t' && c != '\n' && (c < 32 || c == 127)) {
        output_char(tty, '^');
        output_char(tty, c ^ 64);
    } else output_char(tty, c);
    mutex_unlock(&ldata->output_lock);
}

void n_tty_set_termios(struct tty_struct *tty, const struct ktermios *old)
{
    struct n_tty_data *ldata = tty->disc_data;
    if ((old->c_lflag ^ tty->termios.c_lflag) & (ICANON | EXTPROC)) {
        unsigned long flags;
        spin_lock_irqsave(&ldata->read_lock, flags);
        __builtin_memset(ldata->read_flags, 0, sizeof(ldata->read_flags));
        ldata->canon_head = ldata->read_head;
        if (canonical(tty) && ldata->read_head != ldata->read_tail)
            set_bit(MASK(ldata->read_head - 1), ldata->read_flags);
        ldata->lnext = false;
        spin_unlock_irqrestore(&ldata->read_lock, flags);
    }
    if ((old->c_iflag & IXON) && !I_IXON(tty) && tty->flow.stopped) {
        tty->flow.stopped = false;
        if (!tty->flow.tco_stopped && tty->ops->start) tty->ops->start(tty);
    }
    wake_up_interruptible(&tty->read_wait);
    tty_wakeup(tty);
}

static void n_tty_signal(struct tty_struct *tty, int sig, u8 c)
{
    if (!(tty->termios.c_lflag & NOFLSH)) {
        n_tty_flush_buffer(tty);
        tty_driver_flush_buffer(tty);
    }
    if (I_IXON(tty)) {
        tty->flow.stopped = false;
        if (tty->ops->start) tty->ops->start(tty);
    }
    if (c) echo_char(tty, c, false);
    tty_signal(tty, sig);
}

static bool word_char(u8 ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= '0' && ch <= '9') || ch == '_';
}

static void eraser(struct tty_struct *tty, u8 c)
{
    struct n_tty_data *ldata = tty->disc_data;
    bool kill = c == tty->termios.c_cc[VKILL];
    bool word = c == tty->termios.c_cc[VWERASE];
    bool chars = false;
    unsigned long flags;
    spin_lock_irqsave(&ldata->read_lock, flags);
    size_t start = ldata->read_head;
    size_t end = start;
    while (end != ldata->canon_head) {
        size_t pos = end - 1;
        while (pos != ldata->canon_head && is_continuation(tty, ldata->read_buf[MASK(pos)])) --pos;
        u8 ch = ldata->read_buf[MASK(pos)];
        if (word) {
            if (word_char(ch)) chars = true;
            else if (chars) break;
        }
        end = pos;
        if (!word && !kill) break;
    }
    ldata->read_head = end;
    spin_unlock_irqrestore(&ldata->read_lock, flags);
    if (!L_ECHO(tty) || end == start) return;
    if (!(tty->termios.c_lflag & ECHOE) || (kill && !(tty->termios.c_lflag & ECHOKE))) {
        echo_char(tty, c, false);
        if (kill && (tty->termios.c_lflag & ECHOK)) echo_char(tty, '\n', false);
        return;
    }
    while (start != end) {
        size_t i = MASK(--start);
        unsigned int width = ldata->widths[i];
        if (ldata->read_buf[i] == '\t') {
            mutex_lock(&ldata->output_lock);
            while (width--) output_char(tty, '\b');
            mutex_unlock(&ldata->output_lock);
        } else while (width--) echo_char(tty, c, true);
    }
}

size_t n_tty_receive_buf2(struct tty_struct *tty, const u8 *cp, const u8 *fp, size_t count)
{
    struct n_tty_data *ldata = tty->disc_data;
    struct ktermios *term = &tty->termios;
    size_t i;
    for (i = 0; i < count; ++i) {
        u8 c = cp[i], status = fp ? fp[i] : TTY_NORMAL;
        if (status == TTY_OVERRUN) continue;
        if (status == TTY_BREAK) {
            if (I_IGNBRK(tty)) continue;
            if (term->c_iflag & BRKINT) { n_tty_signal(tty, 2, 0); continue; }
            c = 0;
        } else if (status && I_INPCK(tty)) {
            if (I_IGNPAR(tty)) continue;
            c = 0;
        }
        bool literal = ldata->lnext || (term->c_lflag & EXTPROC);
        if (term->c_iflag & ISTRIP) c &= 0x7f;
        if (!literal) {
            if (c && (term->c_lflag & ISIG)) {
                int sig = c == term->c_cc[VINTR] ? 2 : c == term->c_cc[VQUIT] ? 3 :
                          c == term->c_cc[VSUSP] ? 20 : 0;
                if (sig) { n_tty_signal(tty, sig, c); continue; }
            }
            if (I_IXON(tty) && (term->c_iflag & IXANY) && tty->flow.stopped &&
                c != STOP_CHAR(tty) && c != START_CHAR(tty)) {
                tty->flow.stopped = false;
                if (tty->ops->start) tty->ops->start(tty);
            }
            if (c == '\r') {
                if (term->c_iflag & IGNCR) continue;
                if (term->c_iflag & ICRNL) c = '\n';
            } else if (c == '\n' && (term->c_iflag & INLCR)) c = '\r';
            if (I_IXON(tty) && c && (c == START_CHAR(tty) || c == STOP_CHAR(tty))) {
                tty->flow.stopped = c == STOP_CHAR(tty);
                if (tty->flow.stopped && tty->ops->stop) tty->ops->stop(tty);
                if (!tty->flow.stopped && tty->ops->start) tty->ops->start(tty);
                continue;
            }
        }
        unsigned long flags;
        spin_lock_irqsave(&ldata->read_lock, flags);
        bool canon = canonical(tty);
        bool control = canon && c && !literal;
        ldata->lnext = false;
        if (control && c == term->c_cc[VLNEXT] && (term->c_lflag & IEXTEN)) {
            ldata->lnext = true;
            spin_unlock_irqrestore(&ldata->read_lock, flags);
            continue;
        }
        if (control && (c == term->c_cc[VERASE] || c == term->c_cc[VKILL] ||
            (c == term->c_cc[VWERASE] && (term->c_lflag & IEXTEN)))) {
            spin_unlock_irqrestore(&ldata->read_lock, flags);
            eraser(tty, c);
            continue;
        }
        bool eof = control && c == term->c_cc[VEOF];
        bool end = control && (eof || c == '\n' || c == term->c_cc[VEOL] ||
                       ((term->c_lflag & IEXTEN) && c == term->c_cc[VEOL2]));
        size_t used = ldata->read_head - ldata->read_tail;
        if (used >= N_TTY_BUF_SIZE - !end) {
            bool discard = canon && !readable(tty) && !end;
            spin_unlock_irqrestore(&ldata->read_lock, flags);
            if (discard) continue;
            break;
        }
        size_t pos = MASK(ldata->read_head++);
        ldata->read_buf[pos] = eof ? 0 : c;
        ldata->widths[pos] = is_continuation(tty, c) ? 0 : c == '\t' ? 8 - (ldata->column & 7) :
            ((term->c_lflag & ECHOCTL) && (c < 32 || c == 127)) ? 2 : 1;
        if (end) {
            set_bit(pos, ldata->read_flags);
            ldata->canon_head = ldata->read_head;
        } else clear_bit(pos, ldata->read_flags);
        spin_unlock_irqrestore(&ldata->read_lock, flags);
        if (!eof && !(term->c_lflag & EXTPROC)) echo_char(tty, c, false);
    }
    if (i && tty->ops->flush_chars) tty->ops->flush_chars(tty);
    if (i && readable(tty)) wake_up_interruptible_poll(&tty->read_wait, POLLIN | POLLRDNORM);
    return i;
}

static bool packet_ready(struct tty_struct *tty)
{
    return tty->ctrl.packet && tty->link && tty->link->ctrl.pktstatus;
}

static bool input_ready(struct tty_struct *tty)
{
    return readable(tty) || packet_ready(tty) || test_bit(TTY_HUPPED, &tty->flags) ||
           test_bit(TTY_OTHER_CLOSED, &tty->flags);
}

static ssize_t read_locked(struct tty_struct *tty, struct file *file, struct iov_iter *to)
{
    struct n_tty_data *ldata = tty->disc_data;
    bool canon = canonical(tty);
    unsigned int min = canon ? 1 : tty->termios.c_cc[VMIN];
    unsigned int time = canon ? 0 : tty->termios.c_cc[VTIME];
    if (min > iov_iter_count(to)) min = iov_iter_count(to);
    size_t done = 0;
    while (iov_iter_count(to)) {
        if (!readable(tty)) tty_buffer_flush_work(tty->port);
        if (packet_ready(tty)) {
            if (done) break;
            unsigned long flags;
            spin_lock_irqsave(&tty->link->ctrl.lock, flags);
            u8 status = tty->link->ctrl.pktstatus;
            tty->link->ctrl.pktstatus = 0;
            spin_unlock_irqrestore(&tty->link->ctrl.lock, flags);
            if (status) return copy_to_iter(&status, 1, to) ? 1 : -EFAULT;
        }
        if (!readable(tty)) {
            if (test_bit(TTY_OTHER_CLOSED, &tty->flags)) {
                if (done || tty->driver->subtype == PTY_TYPE_SLAVE) break;
                return -EIO;
            }
            if (test_bit(TTY_HUPPED, &tty->flags) || (!time && !min)) break;
            if (file->f_flags & O_NONBLOCK) return done ? (ssize_t)done : -EAGAIN;
            int rc;
            if (time && (done || !min)) {
                rc = wait_event_interruptible_timeout(tty->read_wait,
                    input_ready(tty), (time * HZ + 9) / 10);
                if (!rc) break;
            } else {
                rc = wait_event_interruptible(tty->read_wait,
                    input_ready(tty));
            }
            if (rc < 0) return done ? (ssize_t)done : rc;
            continue;
        }
        if (!done && tty->ctrl.packet) {
            u8 status = TIOCPKT_DATA;
            if (!copy_to_iter(&status, 1, to)) return -EFAULT;
            ++done;
            if (!iov_iter_count(to)) break;
        }
        u8 buf[256];
        size_t len = 0;
        bool end = false, eof = false;
        unsigned long flags;
        spin_lock_irqsave(&ldata->read_lock, flags);
        size_t start = ldata->read_tail, n = readable(tty);
        while (len < n && len < sizeof(buf) && len < iov_iter_count(to)) {
            unsigned int pos = MASK(start + len);
            end = canon && test_bit(pos, ldata->read_flags);
            eof = end && !ldata->read_buf[pos];
            if (!eof) buf[len++] = ldata->read_buf[pos];
            if (end) break;
        }
        spin_unlock_irqrestore(&ldata->read_lock, flags);
        size_t copied = copy_to_iter(buf, len, to);
        spin_lock_irqsave(&ldata->read_lock, flags);
        if (ldata->read_tail == start)
            ldata->read_tail += copied + (eof && copied == len);
        spin_unlock_irqrestore(&ldata->read_lock, flags);
        if (tty->port) schedule_work(&tty->port->buf.work);
        done += copied;
        if (copied != len) return done ? (ssize_t)done : -EFAULT;
        if (end || (!canon && done >= min && !readable(tty))) break;
    }
    return done;
}

ssize_t n_tty_read(struct tty_struct *tty, struct file *file, struct iov_iter *to)
{
    struct n_tty_data *ldata = tty->disc_data;
    if (!mutex_trylock(&ldata->atomic_read_lock)) {
        if (file->f_flags & O_NONBLOCK) return -EAGAIN;
        int rc = mutex_lock_interruptible(&ldata->atomic_read_lock);
        if (rc) return rc;
    }
    ssize_t rc = read_locked(tty, file, to);
    mutex_unlock(&ldata->atomic_read_lock);
    return rc;
}

ssize_t n_tty_write(struct tty_struct *tty, struct file *file, struct iov_iter *from)
{
    struct n_tty_data *ldata = tty->disc_data;
    size_t done = 0;
    while (iov_iter_count(from)) {
        u8 buf[512];
        struct iov_iter peek = *from;
        size_t len = copy_from_iter(buf, iov_iter_count(from) < sizeof(buf) ?
                                        iov_iter_count(from) : sizeof(buf), &peek);
        if (!len) return done ? (ssize_t)done : -EFAULT;
        if (test_bit(TTY_HUPPED, &tty->flags) ||
            (tty->driver->type == TTY_DRIVER_TYPE_PTY && tty->driver->subtype == PTY_TYPE_SLAVE &&
             test_bit(TTY_OTHER_CLOSED, &tty->flags))) return done ? (ssize_t)done : -EIO;
        mutex_lock(&ldata->output_lock);
        ssize_t n;
        unsigned int need = 1;
        if (tty->termios.c_oflag & OPOST) {
            size_t run = 0;
            while (run < len && buf[run] >= 32 && buf[run] != 127 &&
                   !(tty->termios.c_oflag & OLCUC)) ++run;
            if (run) {
                n = tty->ops->write(tty, buf, run);
                for (ssize_t i = 0; i < n; ++i)
                    if (!is_continuation(tty, buf[i])) ++ldata->column;
            }
            else {
                if (buf[0] == '\n' && (tty->termios.c_oflag & ONLCR)) need = 2;
                if (buf[0] == '\t' && (tty->termios.c_oflag & TABDLY) == TAB3)
                    need = 8 - (ldata->column & 7);
                n = output_char(tty, buf[0]);
            }
        } else n = tty->ops->write(tty, buf, len);
        mutex_unlock(&ldata->output_lock);
        if (n < 0 || (size_t)n > len) return done ? (ssize_t)done : n < 0 ? n : -EIO;
        if (n) {
            iov_iter_advance(from, n);
            done += n;
        } else {
            if (file->f_flags & O_NONBLOCK) return done ? (ssize_t)done : -EAGAIN;
            if (done && tty->ops->flush_chars) tty->ops->flush_chars(tty);
            int rc = wait_event_interruptible(tty->write_wait,
                tty_write_room(tty) >= need || test_bit(TTY_HUPPED, &tty->flags) ||
                test_bit(TTY_OTHER_CLOSED, &tty->flags));
            if (rc) return done ? (ssize_t)done : rc;
        }
    }
    return done;
}

__poll_t n_tty_poll(struct tty_struct *tty, struct file *file, poll_table *wait)
{
    poll_wait(file, &tty->read_wait, wait);
    poll_wait(file, &tty->write_wait, wait);
    if (!readable(tty)) tty_buffer_flush_work(tty->port);
    unsigned int min = canonical(tty) || tty->termios.c_cc[VTIME] ? 1 : tty->termios.c_cc[VMIN];
    __poll_t mask = readable(tty) >= (min ? min : 1) ? POLLIN | POLLRDNORM : 0;
    if (packet_ready(tty)) mask |= POLLIN | POLLRDNORM | POLLPRI;
    if (test_bit(TTY_OTHER_CLOSED, &tty->flags)) mask |= POLLHUP;
    if (tty_write_room(tty)) mask |= POLLOUT | POLLWRNORM;
    return mask;
}
