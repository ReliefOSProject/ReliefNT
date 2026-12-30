/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/tty_flip.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include "serial_base.h"

static struct uart_port *tty_uart(struct tty_struct *tty)
{
    struct uart_state *state = tty->driver_data;
    return state ? state->uart_port : NULL;
}

void uart_write_wakeup(struct uart_port *port)
{
    struct tty_port *tport = &port->state->port;
    if (tport->client_ops->write_wakeup) tport->client_ops->write_wakeup(tport);
}
EXPORT_SYMBOL(uart_write_wakeup);

void uart_update_timeout(struct uart_port *port, unsigned int cflag, unsigned int baud)
{
    unsigned int bits = 7 + ((cflag & CSIZE) >> 4) + !!(cflag & CSTOPB) + !!(cflag & PARENB);
    port->frame_time = baud ? (bits * 1000000000ULL + baud - 1) / baud : 0;
}
EXPORT_SYMBOL(uart_update_timeout);

unsigned int uart_get_baud_rate(struct uart_port *port, struct ktermios *termios,
                                const struct ktermios *old, unsigned int min, unsigned int max)
{
    (void)port;
    unsigned int baud = tty_termios_baud_rate(termios);
    bool hangup = !baud;
    if (hangup) baud = 9600;
    if (baud >= min && baud <= max) return baud;
    if (old) baud = tty_termios_baud_rate(old);
    if (baud > max) baud = max;
    if (baud < min) baud = min;
    if (!hangup) tty_termios_encode_baud_rate(termios, baud, baud);
    return baud;
}
EXPORT_SYMBOL(uart_get_baud_rate);

unsigned int uart_get_divisor(struct uart_port *port, unsigned int baud)
{
    if (!baud) return 0;
    if (baud == 38400 && (port->flags & ASYNC_SPD_MASK) == ASYNC_SPD_CUST)
        return port->custom_divisor;
    return (port->uartclk + 8ULL * baud) / (16ULL * baud);
}
EXPORT_SYMBOL(uart_get_divisor);

void uart_console_write(struct uart_port *port, const char *s, unsigned int count,
                         void (*putchar)(struct uart_port *, unsigned char))
{
    while (count--) {
        if (*s == '\n') putchar(port, '\r');
        putchar(port, *s++);
    }
}
EXPORT_SYMBOL_GPL(uart_console_write);

int uart_match_port(const struct uart_port *a, const struct uart_port *b)
{
    if (a->iotype != b->iotype) return 0;
    if (a->iotype == UPIO_PORT) return a->iobase == b->iobase;
    if (a->iotype == UPIO_HUB6) return a->iobase == b->iobase && a->hub6 == b->hub6;
    return a->mapbase == b->mapbase;
}
EXPORT_SYMBOL(uart_match_port);

void uart_insert_char(struct uart_port *port, unsigned int status, unsigned int overrun,
                       unsigned int ch, unsigned int flag)
{
    struct tty_port *tport = &port->state->port;
    if (!(status & port->ignore_status_mask & ~overrun) &&
        !tty_insert_flip_char(tport, ch, flag)) ++port->icount.buf_overrun;
    if ((status & overrun & ~port->ignore_status_mask) &&
        !tty_insert_flip_char(tport, 0, TTY_OVERRUN)) ++port->icount.buf_overrun;
}
EXPORT_SYMBOL_GPL(uart_insert_char);

void uart_handle_cts_change(struct uart_port *port, bool active)
{
    ++port->icount.cts;
    struct tty_port *tport = &port->state->port;
    if (test_bit(TTY_PORT_CTS_FLOW, &tport->iflags)) {
        port->hw_stopped = !active;
        if (active) {
            port->ops->start_tx(port);
            uart_write_wakeup(port);
        } else port->ops->stop_tx(port);
    }
}
EXPORT_SYMBOL_GPL(uart_handle_cts_change);

void uart_handle_dcd_change(struct uart_port *port, bool active)
{
    ++port->icount.dcd;
    struct tty_port *tport = &port->state->port;
    if (active) wake_up_interruptible(&tport->open_wait);
    else if (test_bit(TTY_PORT_CHECK_CD, &tport->iflags)) tty_port_tty_hangup(tport, true);
}
EXPORT_SYMBOL_GPL(uart_handle_dcd_change);

static void uart_set_termios(struct tty_struct *tty, const struct ktermios *old)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return;
    struct tty_port *tport = &port->state->port;
    if (C_CRTSCTS(tty)) set_bit(TTY_PORT_CTS_FLOW, &tport->iflags);
    else clear_bit(TTY_PORT_CTS_FLOW, &tport->iflags);
    if (C_CLOCAL(tty)) clear_bit(TTY_PORT_CHECK_CD, &tport->iflags);
    else set_bit(TTY_PORT_CHECK_CD, &tport->iflags);
    if (port->ops->set_termios) port->ops->set_termios(port, &tty->termios, old);
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    if (!tty_get_baud_rate(tty)) port->mctrl &= ~(TIOCM_DTR | TIOCM_RTS);
    else if (!old || !tty_termios_baud_rate(old)) port->mctrl |= TIOCM_DTR | TIOCM_RTS;
    if (port->ops->set_mctrl) port->ops->set_mctrl(port, port->mctrl);
    if (port->hw_stopped && !C_CRTSCTS(tty)) {
        port->hw_stopped = 0;
        port->ops->start_tx(port);
    }
    uart_port_unlock_irqrestore(port, flags);
}

static void uart_change_pm(struct uart_state *state, enum uart_pm_state next)
{
    struct uart_port *port = state->uart_port;
    if (state->pm_state == next) return;
    if (port->ops->pm) port->ops->pm(port, next, state->pm_state);
    state->pm_state = next;
}

static int uart_port_activate(struct tty_port *tport, struct tty_struct *tty)
{
    struct uart_state *state = container_of(tport, struct uart_state, port);
    struct uart_port *port = state->uart_port;
    if (!port || (port->flags & UPF_DEAD)) return -ENODEV;
    int rc = tty_port_alloc_xmit_buf(tport);
    if (rc) return rc;
    uart_change_pm(state, UART_PM_STATE_ON);
    if (port->ops->startup) rc = port->ops->startup(port);
    if (rc) {
        if (!uart_console(port)) uart_change_pm(state, UART_PM_STATE_OFF);
        tty_port_free_xmit_buf(tport);
        return rc;
    }
    if (uart_console(port) && port->cons->cflag) {
        tty->termios.c_cflag = port->cons->cflag;
        tty->termios.c_ispeed = port->cons->ispeed;
        tty->termios.c_ospeed = port->cons->ospeed;
        port->cons->cflag = 0;
    }
    uart_set_termios(tty, NULL);
    return 0;
}

static void uart_port_shutdown(struct tty_port *tport)
{
    struct uart_state *state = container_of(tport, struct uart_state, port);
    struct uart_port *port = state->uart_port;
    if (!port) return;
    if (port->ops->shutdown) port->ops->shutdown(port);
    if (!uart_console(port)) uart_change_pm(state, UART_PM_STATE_OFF);
    tty_port_free_xmit_buf(tport);
}

static const struct tty_port_operations uart_port_ops = {
    .activate = uart_port_activate,
    .shutdown = uart_port_shutdown,
};

static int uart_open(struct tty_struct *tty, struct file *filp)
{
    struct uart_driver *reg = tty->driver->driver_state;
    struct uart_state *state = &reg->state[tty->index];
    tty->driver_data = state;
    return tty_port_open(&state->port, tty, filp);
}

static void uart_close(struct tty_struct *tty, struct file *filp)
{
    tty_port_close(tty->port, tty, filp);
}

static void uart_hangup(struct tty_struct *tty)
{
    if (tty->port) tty_port_hangup(tty->port);
}

static ssize_t uart_write(struct tty_struct *tty, const u8 *buf, size_t count)
{
    struct uart_port *port = tty_uart(tty);
    if (!port || !tty->port || !tty->port->xmit_buf) return -EIO;
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    unsigned int written = kfifo_in(&tty->port->xmit_fifo, buf, count);
    if (written && !uart_tx_stopped(port)) port->ops->start_tx(port);
    uart_port_unlock_irqrestore(port, flags);
    return written;
}

static unsigned int uart_write_room(struct tty_struct *tty)
{
    return tty->port && tty->port->xmit_buf ? kfifo_avail(&tty->port->xmit_fifo) : 0;
}

static unsigned int uart_chars_in_buffer(struct tty_struct *tty)
{
    return tty->port && tty->port->xmit_buf ? kfifo_len(&tty->port->xmit_fifo) : 0;
}

static void uart_flush_buffer(struct tty_struct *tty)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return;
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    kfifo_reset(&tty->port->xmit_fifo);
    if (port->ops->flush_buffer) port->ops->flush_buffer(port);
    uart_port_unlock_irqrestore(port, flags);
    tty_wakeup(tty);
}

static void uart_stop(struct tty_struct *tty)
{
    struct uart_port *port = tty_uart(tty);
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    port->ops->stop_tx(port);
    uart_port_unlock_irqrestore(port, flags);
}

static void uart_start(struct tty_struct *tty)
{
    struct uart_port *port = tty_uart(tty);
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    if (!uart_tx_stopped(port) && !kfifo_is_empty(&tty->port->xmit_fifo))
        port->ops->start_tx(port);
    uart_port_unlock_irqrestore(port, flags);
}

static void uart_send_xchar(struct tty_struct *tty, char ch)
{
    struct uart_port *port = tty_uart(tty);
    if (port->ops->send_xchar) { port->ops->send_xchar(port, ch); return; }
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    port->x_char = ch;
    if (ch) port->ops->start_tx(port);
    uart_port_unlock_irqrestore(port, flags);
}

static int uart_tiocmget(struct tty_struct *tty)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return -EIO;
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    unsigned int value = port->mctrl;
    if (port->ops->get_mctrl) value |= port->ops->get_mctrl(port);
    uart_port_unlock_irqrestore(port, flags);
    return value;
}

static int uart_tiocmset(struct tty_struct *tty, unsigned int set, unsigned int clear)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return -EIO;
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    port->mctrl = (port->mctrl | set) & ~clear;
    if (port->ops->set_mctrl) port->ops->set_mctrl(port, port->mctrl);
    uart_port_unlock_irqrestore(port, flags);
    return 0;
}

static int uart_get_icount(struct tty_struct *tty, struct serial_icounter_struct *icount)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return -EIO;
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    struct uart_icount c = port->icount;
    uart_port_unlock_irqrestore(port, flags);
    *icount = (struct serial_icounter_struct){
        .cts = c.cts, .dsr = c.dsr, .rng = c.rng, .dcd = c.dcd, .rx = c.rx, .tx = c.tx,
        .frame = c.frame, .overrun = c.overrun, .parity = c.parity, .brk = c.brk,
        .buf_overrun = c.buf_overrun,
    };
    return 0;
}

static int uart_get_serial(struct tty_struct *tty, struct serial_struct *info)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return -EIO;
    *info = (struct serial_struct){
        .type = port->type, .line = port->line, .port = port->iobase,
        .port_high = (u64)port->iobase >> 32, .irq = port->irq,
        .flags = port->flags & ASYNC_FLAGS, .xmit_fifo_size = port->fifosize,
        .custom_divisor = port->custom_divisor, .baud_base = port->uartclk / 16,
        .close_delay = jiffies_to_msecs(tty->port->close_delay) / 10,
        .closing_wait = tty->port->closing_wait == ASYNC_CLOSING_WAIT_NONE ?
                        ASYNC_CLOSING_WAIT_NONE : jiffies_to_msecs(tty->port->closing_wait) / 10,
        .io_type = port->iotype, .hub6 = port->hub6, .iomem_reg_shift = port->regshift,
        .iomem_base = (unsigned char *)(uintptr_t)port->mapbase,
    };
    return 0;
}

static int uart_break_ctl(struct tty_struct *tty, int state)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return -EIO;
    if (port->ops->break_ctl) port->ops->break_ctl(port, state);
    return 0;
}

static void uart_wait_until_sent(struct tty_struct *tty, int timeout)
{
    struct uart_port *port = tty_uart(tty);
    if (!port || !port->ops->tx_empty || !port->fifosize) return;
    unsigned long limit = uart_fifo_timeout(port) * 2;
    if (timeout > 0 && (unsigned long)timeout < limit) limit = timeout;
    unsigned long end = jiffies + limit;
    while (!port->ops->tx_empty(port) && time_before(jiffies, end))
        if (msleep_interruptible(1)) break;
}

static int uart_ioctl(struct tty_struct *tty, unsigned int cmd, unsigned long arg)
{
    struct uart_port *port = tty_uart(tty);
    if (!port) return -EIO;
    if (cmd == TIOCSERGETLSR && port->ops->tx_empty) {
        unsigned int value = port->ops->tx_empty(port);
        if (port->x_char || (!uart_tx_stopped(port) && uart_chars_in_buffer(tty)))
            value &= ~TIOCSER_TEMT;
        return put_user(value, (unsigned int __user *)arg);
    }
    if (cmd == TIOCGRS485)
        return copy_to_user((void __user *)arg, &port->rs485, sizeof(port->rs485)) ? -EFAULT : 0;
    return port->ops->ioctl ? port->ops->ioctl(port, cmd, arg) : -ENOTTY;
}

static const struct tty_operations uart_ops = {
    .open = uart_open, .close = uart_close, .hangup = uart_hangup,
    .write = uart_write, .write_room = uart_write_room,
    .chars_in_buffer = uart_chars_in_buffer, .flush_buffer = uart_flush_buffer,
    .start = uart_start, .stop = uart_stop, .set_termios = uart_set_termios,
    .send_xchar = uart_send_xchar, .break_ctl = uart_break_ctl,
    .tiocmget = uart_tiocmget, .tiocmset = uart_tiocmset,
    .get_icount = uart_get_icount, .get_serial = uart_get_serial,
    .wait_until_sent = uart_wait_until_sent, .ioctl = uart_ioctl,
};

int uart_register_driver(struct uart_driver *reg)
{
    if (!reg || reg->nr <= 0 || reg->state) return -EINVAL;
    struct tty_driver *drv = tty_alloc_driver(reg->nr, TTY_DRIVER_REAL_RAW | TTY_DRIVER_DYNAMIC_DEV);
    if (IS_ERR(drv)) return PTR_ERR(drv);
    reg->state = kcalloc(reg->nr, sizeof(*reg->state), GFP_KERNEL);
    if (!reg->state) { tty_driver_kref_put(drv); return -ENOMEM; }
    reg->tty_driver = drv;
    drv->owner = reg->owner;
    drv->driver_name = reg->driver_name;
    drv->name = reg->dev_name;
    drv->major = reg->major;
    drv->minor_start = reg->minor;
    drv->type = TTY_DRIVER_TYPE_SERIAL;
    drv->subtype = SERIAL_TYPE_NORMAL;
    drv->init_termios = tty_std_termios;
    drv->init_termios.c_cflag = B9600 | CS8 | CREAD | HUPCL | CLOCAL;
    drv->init_termios.c_ispeed = drv->init_termios.c_ospeed = 9600;
    drv->driver_state = reg;
    tty_set_operations(drv, &uart_ops);
    for (int i = 0; i < reg->nr; ++i) {
        struct uart_state *state = &reg->state[i];
        tty_port_init(&state->port);
        state->port.ops = &uart_port_ops;
        state->pm_state = UART_PM_STATE_UNDEFINED;
        init_waitqueue_head(&state->remove_wait);
    }
    int rc = tty_register_driver(drv);
    if (rc) {
        for (int i = 0; i < reg->nr; ++i) tty_port_destroy(&reg->state[i].port);
        kfree(reg->state);
        tty_driver_kref_put(drv);
        reg->tty_driver = NULL;
        reg->state = NULL;
    }
    return rc;
}
EXPORT_SYMBOL(uart_register_driver);

void uart_unregister_driver(struct uart_driver *reg)
{
    if (!reg || !reg->state) return;
    for (int i = 0; i < reg->nr; ++i) {
        if (reg->state[i].uart_port) uart_remove_one_port(reg, reg->state[i].uart_port);
        tty_port_destroy(&reg->state[i].port);
    }
    tty_unregister_driver(reg->tty_driver);
    tty_driver_kref_put(reg->tty_driver);
    kfree(reg->state);
    reg->state = NULL;
    reg->tty_driver = NULL;
}
EXPORT_SYMBOL(uart_unregister_driver);

int serial_core_register_port(struct uart_driver *reg, struct uart_port *port)
{
    struct uart_state *state = &reg->state[port->line];
    state->pm_state = UART_PM_STATE_UNDEFINED;
    state->uart_port = port;
    port->state = state;
    port->minor = reg->minor + port->line;
    port->cons = reg->cons;
    port->flags &= ~UPF_DEAD;
    spin_lock_init(&port->lock);
    int rc = port->ops->request_port ? port->ops->request_port(port) : 0;
    if (rc) goto clear;
    uart_change_pm(state, UART_PM_STATE_ON);
    if (!uart_console(port)) uart_change_pm(state, UART_PM_STATE_OFF);
    struct device *dev = tty_port_register_device_attr(&state->port, reg->tty_driver, port->line,
                                         &port->port_dev->dev, port, port->tty_groups);
    if (!IS_ERR(dev)) return 0;
    rc = PTR_ERR(dev);
    uart_change_pm(state, UART_PM_STATE_OFF);
    if (port->ops->release_port) port->ops->release_port(port);
clear:
    state->uart_port = NULL;
    port->state = NULL;
    return rc;
}

void serial_core_unregister_port(struct uart_driver *reg, struct uart_port *port)
{
    port->flags |= UPF_DEAD;
    tty_unregister_device(reg->tty_driver, port->line);
    struct tty_struct *tty = tty_port_tty_get(&port->state->port);
    if (tty) {
        tty_vhangup(tty);
        tty_kref_put(tty);
    }
    uart_change_pm(port->state, UART_PM_STATE_OFF);
    if (port->ops->release_port) port->ops->release_port(port);
    port->state->uart_port = NULL;
    port->state = NULL;
}

struct tty_driver *uart_console_device(struct console *co, int *index)
{
    struct uart_driver *drv = co->data;
    *index = co->index;
    return drv->tty_driver;
}
EXPORT_SYMBOL_GPL(uart_console_device);

void uart_parse_options(const char *options, int *baud, int *parity, int *bits, int *flow)
{
    if (!options) return;
    unsigned int n = 0;
    while (*options >= '0' && *options <= '9') {
        if (n > 10000000) return;
        n = 10 * n + *options++ - '0';
    }
    if (n) *baud = n;
    if (*options) *parity = *options++;
    if (*options >= '5' && *options <= '8') *bits = *options++ - '0';
    if (*options) *flow = *options;
}
EXPORT_SYMBOL_GPL(uart_parse_options);

int uart_set_options(struct uart_port *port, struct console *co, int baud,
                     int parity, int bits, int flow)
{
    struct ktermios t = { .c_cflag = CREAD | HUPCL | CLOCAL };
    t.c_cflag |= bits == 7 ? CS7 : CS8;
    if (parity == 'e') t.c_cflag |= PARENB;
    if (parity == 'o') t.c_cflag |= PARENB | PARODD;
    if (flow == 'r') t.c_cflag |= CRTSCTS;
    tty_termios_encode_baud_rate(&t, baud, baud);
    port->mctrl |= TIOCM_DTR;
    port->ops->set_termios(port, &t, NULL);
    if (co) {
        co->cflag = t.c_cflag;
        co->ispeed = t.c_ispeed;
        co->ospeed = t.c_ospeed;
    }
    return 0;
}
EXPORT_SYMBOL_GPL(uart_set_options);
