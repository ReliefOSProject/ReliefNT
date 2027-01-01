/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/io.h>
#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/tty_flip.h>
#include <asm/processor.h>
#include "8250.h"

#define COM1_CONSOLE_TX_SIZE (32u * 1024u)

/* One legacy COM1 console can own this queue. Its port lock protects all
 * fields after ownership is published. TTY writes retain their own FIFO. */
static struct {
    struct uart_8250_port *owner;
    unsigned int tail, count, dropped;
    bool routed, last_cr;
    u8 data[COM1_CONSOLE_TX_SIZE];
} console_tx;

bool serial8250_console_tx_owned(struct uart_8250_port *up)
{
    return READ_ONCE(console_tx.owner) == up;
}

static bool console_tx_pending(struct uart_8250_port *up)
{
    return serial8250_console_tx_owned(up) && (console_tx.count || console_tx.dropped);
}

static void console_tx_put(u8 ch)
{
    console_tx.data[(console_tx.tail + console_tx.count) & (COM1_CONSOLE_TX_SIZE - 1)] = ch;
    ++console_tx.count;
    console_tx.last_cr = ch == '\r';
}

static void console_tx_enqueue(const char *text, unsigned int count)
{
    unsigned int room = COM1_CONSOLE_TX_SIZE - console_tx.count;
    unsigned int needed = count;
    bool cr = console_tx.last_cr;
    for (unsigned int i = 0; i < count && needed <= room; ++i) {
        if (text[i] == '\n' && !cr) ++needed;
        cr = text[i] == '\r';
    }
    if (needed > room) {
        if (console_tx.dropped != ~0u) ++console_tx.dropped;
        return;
    }
    for (unsigned int i = 0; i < count; ++i) {
        if (text[i] == '\n' && !console_tx.last_cr) console_tx_put('\r');
        console_tx_put(text[i]);
    }
}

/* The caller has seen THRE and owns the UART. Emit the loss notice after
 * draining earlier records, without using printk from the interrupt handler. */
static void console_tx_fill(struct uart_8250_port *up)
{
    if (!console_tx.count && console_tx.dropped) {
        char message[80];
        int len = snprintf(message, sizeof(message),
                           "[serial] transmit queue full, dropped %u records\n", console_tx.dropped);
        console_tx.dropped = 0;
        console_tx_enqueue(message, (unsigned int)len);
    }
    unsigned int batch = console_tx.count < up->tx_loadsz ? console_tx.count : up->tx_loadsz;
    for (unsigned int i = 0; i < batch; ++i) {
        serial_out(up, UART_TX, console_tx.data[console_tx.tail]);
        console_tx.tail = (console_tx.tail + 1) & (COM1_CONSOLE_TX_SIZE - 1);
    }
    console_tx.count -= batch;
}

static void console_tx_drain(struct uart_8250_port *up);

static unsigned int io_serial_in(struct uart_port *port, int offset)
{
    return inb(port->iobase + (offset << port->regshift));
}

static void io_serial_out(struct uart_port *port, int offset, int value)
{
    outb(value, port->iobase + (offset << port->regshift));
}

static unsigned int mem_serial_in(struct uart_port *port, int offset)
{
    void __iomem *addr = port->membase + (offset << port->regshift);
    switch (port->iotype) {
    case UPIO_MEM16: return readw(addr);
    case UPIO_MEM32: return readl(addr);
    case UPIO_MEM32BE: return __builtin_bswap32(readl(addr));
    default: return readb(addr);
    }
}

static void mem_serial_out(struct uart_port *port, int offset, int value)
{
    void __iomem *addr = port->membase + (offset << port->regshift);
    switch (port->iotype) {
    case UPIO_MEM16: writew(value, addr); break;
    case UPIO_MEM32: writel(value, addr); break;
    case UPIO_MEM32BE: writel(__builtin_bswap32(value), addr); break;
    default: writeb(value, addr); break;
    }
}

void serial8250_set_io_from_upio(struct uart_port *port)
{
    if (!port->serial_in)
        port->serial_in = port->iotype == UPIO_PORT ? io_serial_in : mem_serial_in;
    if (!port->serial_out)
        port->serial_out = port->iotype == UPIO_PORT ? io_serial_out : mem_serial_out;
}

static void serial8250_clear_fifos(struct uart_8250_port *up)
{
    if (!(up->capabilities & UART_CAP_FIFO)) return;
    serial_out(up, UART_FCR, UART_FCR_ENABLE_FIFO);
    serial_out(up, UART_FCR, UART_FCR_ENABLE_FIFO | UART_FCR_CLEAR_RCVR | UART_FCR_CLEAR_XMIT);
    serial_out(up, UART_FCR, 0);
}

void serial8250_clear_and_reinit_fifos(struct uart_8250_port *up)
{
    serial8250_clear_fifos(up);
    serial_out(up, UART_FCR, up->fcr);
}
EXPORT_SYMBOL_GPL(serial8250_clear_and_reinit_fifos);

static void serial8250_stop_tx(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    if (!console_tx_pending(up)) serial8250_clear_THRI(up);
}

void serial8250_tx_chars(struct uart_8250_port *up)
{
    struct uart_port *port = &up->port;
    struct tty_port *tport = &port->state->port;
    if (port->x_char) {
        serial_out(up, UART_TX, port->x_char);
        ++port->icount.tx;
        port->x_char = 0;
        return;
    }
    if (console_tx_pending(up)) {
        console_tx_fill(up);
        return;
    }
    if (!tport->xmit_buf || uart_tx_stopped(port)) {
        serial8250_stop_tx(port);
        return;
    }
    u8 ch;
    unsigned int left = up->tx_loadsz;
    while (left-- && uart_fifo_get(port, &ch)) serial_out(up, UART_TX, ch);
    if (kfifo_len(&tport->xmit_fifo) < WAKEUP_CHARS) uart_write_wakeup(port);
    if (kfifo_is_empty(&tport->xmit_fifo)) serial8250_stop_tx(port);
}
EXPORT_SYMBOL_GPL(serial8250_tx_chars);

static void serial8250_start_tx(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    if (up->dma && up->dma->txchan && !up->dma->tx_dma(up)) return;
    if (serial8250_set_THRI(up) && (serial_lsr_in(up) & UART_LSR_THRE))
        serial8250_tx_chars(up);
}

static void serial8250_stop_rx(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    up->ier &= ~(UART_IER_RDI | UART_IER_RLSI);
    serial_out(up, UART_IER, up->ier);
}

static void serial8250_start_rx(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    up->ier |= UART_IER_RDI | UART_IER_RLSI;
    serial_out(up, UART_IER, up->ier);
}

void serial8250_read_char(struct uart_8250_port *up, u16 status)
{
    struct uart_port *port = &up->port;
    unsigned int ch = status & UART_LSR_DR ? serial_in(up, UART_RX) : 0;
    unsigned int flag = TTY_NORMAL;
    ++port->icount.rx;
    status |= up->lsr_saved_flags;
    up->lsr_saved_flags = 0;
    if (status & UART_LSR_BRK_ERROR_BITS) {
        if (status & UART_LSR_BI) {
            ++port->icount.brk;
            status &= ~(UART_LSR_PE | UART_LSR_FE);
            if (port->handle_break) port->handle_break(port);
        } else if (status & UART_LSR_PE) ++port->icount.parity;
        else if (status & UART_LSR_FE) ++port->icount.frame;
        if (status & UART_LSR_OE) ++port->icount.overrun;
        status &= port->read_status_mask;
        if (status & UART_LSR_BI) flag = TTY_BREAK;
        else if (status & UART_LSR_PE) flag = TTY_PARITY;
        else if (status & UART_LSR_FE) flag = TTY_FRAME;
    }
    uart_insert_char(port, status, UART_LSR_OE, ch, flag);
}
EXPORT_SYMBOL_GPL(serial8250_read_char);

u16 serial8250_rx_chars(struct uart_8250_port *up, u16 lsr)
{
    unsigned int left = 256;
    while ((lsr & (UART_LSR_DR | UART_LSR_BI)) && left--) {
        serial8250_read_char(up, lsr);
        lsr = serial_lsr_in(up);
    }
    tty_flip_buffer_push(&up->port.state->port);
    return lsr;
}
EXPORT_SYMBOL_GPL(serial8250_rx_chars);

unsigned int serial8250_modem_status(struct uart_8250_port *up)
{
    struct uart_port *port = &up->port;
    unsigned int msr = serial_in(up, UART_MSR) | up->msr_saved_flags;
    up->msr_saved_flags = 0;
    if ((msr & UART_MSR_ANY_DELTA) && (up->ier & UART_IER_MSI) && port->state) {
        if (msr & UART_MSR_TERI) ++port->icount.rng;
        if (msr & UART_MSR_DDSR) ++port->icount.dsr;
        if (msr & UART_MSR_DDCD) uart_handle_dcd_change(port, msr & UART_MSR_DCD);
        if (msr & UART_MSR_DCTS) uart_handle_cts_change(port, msr & UART_MSR_CTS);
        wake_up_interruptible(&port->state->port.delta_msr_wait);
    }
    return msr;
}
EXPORT_SYMBOL_GPL(serial8250_modem_status);

static bool handle_rx_dma(struct uart_8250_port *up, unsigned int iir)
{
    if (!up->dma || !up->dma->rxchan) return true;
    switch (iir & 0x3f) {
    case UART_IIR_THRI:
        return false;
    case UART_IIR_RDI:
        if (!up->dma->rx_running) return up->dma->rx_dma(up) != 0;
        /* fall through */
    case UART_IIR_RLSI:
    case UART_IIR_RX_TIMEOUT:
        serial8250_rx_dma_flush(up);
        return true;
    default:
        return up->dma->rx_dma(up) != 0;
    }
}

int serial8250_handle_irq(struct uart_port *port, unsigned int iir)
{
    if (iir & UART_IIR_NO_INT) return 0;
    struct uart_8250_port *up = up_to_u8250p(port);
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    u16 status = serial_lsr_in(up);
    if ((status & (UART_LSR_DR | UART_LSR_BI)) && handle_rx_dma(up, iir))
        status = serial8250_rx_chars(up, status);
    serial8250_modem_status(up);
    if ((status & UART_LSR_THRE) && (up->ier & UART_IER_THRI)) serial8250_tx_chars(up);
    uart_port_unlock_irqrestore(port, flags);
    return 1;
}
EXPORT_SYMBOL_GPL(serial8250_handle_irq);

static int serial8250_default_handle_irq(struct uart_port *port)
{
    return serial8250_handle_irq(port, serial_port_in(port, UART_IIR));
}

static unsigned int serial8250_tx_empty(struct uart_port *port)
{
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    struct uart_8250_port *up = up_to_u8250p(port);
    unsigned int lsr = serial8250_tx_dma_running(up) ? 0 : serial_lsr_in(up);
    uart_port_unlock_irqrestore(port, flags);
    return lsr & UART_LSR_TEMT ? TIOCSER_TEMT : 0;
}

unsigned int serial8250_do_get_mctrl(struct uart_port *port)
{
    unsigned int msr = serial8250_modem_status(up_to_u8250p(port));
    return (msr & UART_MSR_DCD ? TIOCM_CAR : 0) | (msr & UART_MSR_DSR ? TIOCM_DSR : 0) |
           (msr & UART_MSR_RI ? TIOCM_RNG : 0) | (msr & UART_MSR_CTS ? TIOCM_CTS : 0);
}
EXPORT_SYMBOL_GPL(serial8250_do_get_mctrl);

static unsigned int serial8250_get_mctrl(struct uart_port *port)
{
    return port->get_mctrl ? port->get_mctrl(port) : serial8250_do_get_mctrl(port);
}

void serial8250_do_set_mctrl(struct uart_port *port, unsigned int mctrl)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    u8 value = up->mcr;
    if (mctrl & TIOCM_DTR) value |= UART_MCR_DTR;
    if (mctrl & TIOCM_RTS) value |= UART_MCR_RTS;
    if (mctrl & TIOCM_OUT1) value |= UART_MCR_OUT1;
    if (mctrl & TIOCM_OUT2) value |= UART_MCR_OUT2;
    if (mctrl & TIOCM_LOOP) value |= UART_MCR_LOOP;
    serial_out(up, UART_MCR, value);
}
EXPORT_SYMBOL_GPL(serial8250_do_set_mctrl);

static void serial8250_set_mctrl(struct uart_port *port, unsigned int mctrl)
{
    if (port->set_mctrl) port->set_mctrl(port, mctrl);
    else serial8250_do_set_mctrl(port, mctrl);
}

void serial8250_console_tx_enable(struct uart_8250_port *up, bool routed)
{
    unsigned long flags;
    uart_port_lock_irqsave(&up->port, &flags);
    console_tx.tail = console_tx.count = console_tx.dropped = 0;
    console_tx.routed = routed;
    console_tx.last_cr = false;
    if (routed) {
        up->port.mctrl |= TIOCM_OUT2;
        serial8250_set_mctrl(&up->port, up->port.mctrl);
    }
    WRITE_ONCE(console_tx.owner, up);
    uart_port_unlock_irqrestore(&up->port, flags);
}

void serial8250_console_tx_disable(struct uart_8250_port *up)
{
    unsigned long flags;
    uart_port_lock_irqsave(&up->port, &flags);
    WRITE_ONCE(console_tx.owner, NULL);
    serial8250_clear_THRI(up);
    uart_port_unlock_irqrestore(&up->port, flags);
}

static void serial8250_enable_ms(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    up->ier |= UART_IER_MSI;
    serial_out(up, UART_IER, up->ier);
}

static void serial8250_break_ctl(struct uart_port *port, int state)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    if (state == -1) up->lcr |= UART_LCR_SBC;
    else up->lcr &= ~UART_LCR_SBC;
    serial_out(up, UART_LCR, up->lcr);
    uart_port_unlock_irqrestore(port, flags);
}

int serial8250_do_startup(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    up->ier = 0;
    serial_out(up, UART_IER, 0);
    /* Console output remains live across ttyS0 opens and closes. Its FIFO
     * can contain bytes even after the software queue has drained. */
    if (serial8250_console_tx_owned(up)) {
        if (up->fcr) serial_out(up, UART_FCR, up->fcr | UART_FCR_CLEAR_RCVR);
        if (console_tx_pending(up)) serial8250_set_THRI(up);
    } else serial8250_clear_fifos(up);
    u8 lsr = serial_in(up, UART_LSR);
    if (lsr != 0xff) {
        (void)serial_in(up, UART_RX);
        (void)serial_in(up, UART_IIR);
        (void)serial_in(up, UART_MSR);
    }
    uart_port_unlock_irqrestore(port, flags);
    if (lsr == 0xff && !(port->flags & UPF_BUGGY_UART)) return -ENODEV;
    int rc = up->ops->setup_irq(up);
    if (rc) return rc;
    if (up->dma && (uart_console(port) || serial8250_request_dma(up))) up->dma = NULL;
    uart_port_lock_irqsave(port, &flags);
    if (port->irq) port->mctrl |= TIOCM_OUT2;
    up->lcr = UART_LCR_WLEN8;
    serial_out(up, UART_LCR, up->lcr);
    serial8250_set_mctrl(port, port->mctrl);
    up->lsr_saved_flags = 0;
    up->msr_saved_flags = 0;
    up->ier |= UART_IER_RDI | UART_IER_RLSI;
    uart_port_unlock_irqrestore(port, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(serial8250_do_startup);

static int serial8250_startup(struct uart_port *port)
{
    return port->startup ? port->startup(port) : serial8250_do_startup(port);
}

void serial8250_do_shutdown(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    up->ier = 0;
    serial_out(up, UART_IER, 0);
    if (!serial8250_console_tx_owned(up) || !console_tx.routed)
        port->mctrl &= ~TIOCM_OUT2;
    port->x_char = 0;
    serial8250_set_mctrl(port, port->mctrl);
    up->lcr &= ~UART_LCR_SBC;
    serial_out(up, UART_LCR, up->lcr);
    if (serial8250_console_tx_owned(up)) {
        if (up->fcr) serial_out(up, UART_FCR, up->fcr | UART_FCR_CLEAR_RCVR);
        if (console_tx_pending(up)) serial8250_set_THRI(up);
    } else serial8250_clear_fifos(up);
    (void)serial_in(up, UART_RX);
    uart_port_unlock_irqrestore(port, flags);
    up->ops->release_irq(up);
    serial8250_release_dma(up);
}
EXPORT_SYMBOL_GPL(serial8250_do_shutdown);

static void serial8250_shutdown(struct uart_port *port)
{
    if (port->shutdown) port->shutdown(port);
    else serial8250_do_shutdown(port);
}

void serial8250_do_set_divisor(struct uart_port *port, unsigned int baud, unsigned int quot)
{
    (void)baud;
    struct uart_8250_port *up = up_to_u8250p(port);
    serial_out(up, UART_LCR, up->lcr | UART_LCR_DLAB);
    if (up->dl_write) up->dl_write(up, quot);
    else {
        serial_out(up, UART_DLL, quot & 0xff);
        serial_out(up, UART_DLM, (quot >> 8) & 0xff);
    }
}
EXPORT_SYMBOL_GPL(serial8250_do_set_divisor);

void serial8250_do_set_termios(struct uart_port *port, struct ktermios *term,
                               const struct ktermios *old)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    unsigned int baud = uart_get_baud_rate(port, term, old,
        (port->uartclk + 16 * 65535 - 1) / (16 * 65535), port->uartclk / 16);
    unsigned int frac = 0;
    unsigned int quot = port->get_divisor ? port->get_divisor(port, baud, &frac)
                                          : uart_get_divisor(port, baud);
    u8 lcr = (term->c_cflag & CSIZE) >> 4;
    if (term->c_cflag & CSTOPB) lcr |= UART_LCR_STOP;
    if (term->c_cflag & PARENB) {
        lcr |= UART_LCR_PARITY;
        if (!(term->c_cflag & PARODD)) lcr |= UART_LCR_EPAR;
        if (term->c_cflag & CMSPAR) lcr |= UART_LCR_SPAR;
    }
    unsigned long flags;
    uart_port_lock_irqsave(port, &flags);
    up->lcr = lcr;
    uart_update_timeout(port, term->c_cflag, baud);
    port->read_status_mask = UART_LSR_DR | UART_LSR_THRE | UART_LSR_OE;
    if (term->c_iflag & INPCK) port->read_status_mask |= UART_LSR_PE | UART_LSR_FE;
    if (term->c_iflag & (BRKINT | PARMRK)) port->read_status_mask |= UART_LSR_BI;
    port->ignore_status_mask = 0;
    if (term->c_iflag & IGNPAR) port->ignore_status_mask |= UART_LSR_PE | UART_LSR_FE;
    if (term->c_iflag & IGNBRK) {
        port->ignore_status_mask |= UART_LSR_BI;
        if (term->c_iflag & IGNPAR) port->ignore_status_mask |= UART_LSR_OE;
    }
    if (!(term->c_cflag & CREAD)) port->ignore_status_mask |= UART_LSR_DR;
    up->ier &= ~UART_IER_MSI;
    if ((term->c_cflag & CRTSCTS) || !(term->c_cflag & CLOCAL)) up->ier |= UART_IER_MSI;
    if (up->capabilities & UART_CAP_AFE) {
        up->mcr &= ~UART_MCR_AFE;
        if (term->c_cflag & CRTSCTS) up->mcr |= UART_MCR_AFE;
    }
    serial_out(up, UART_IER, 0);
    if (port->set_divisor) port->set_divisor(port, baud, quot, frac);
    else serial8250_do_set_divisor(port, baud, quot);
    serial_out(up, UART_LCR, up->lcr);
    if (up->fcr & UART_FCR_ENABLE_FIFO) serial_out(up, UART_FCR, UART_FCR_ENABLE_FIFO);
    serial_out(up, UART_FCR, baud < 2400 ? up->fcr & ~UART_FCR_TRIGGER_MASK : up->fcr);
    serial8250_set_mctrl(port, port->mctrl);
    serial_out(up, UART_IER, up->ier);
    uart_port_unlock_irqrestore(port, flags);
    if (tty_termios_baud_rate(term)) tty_termios_encode_baud_rate(term, baud, baud);
}
EXPORT_SYMBOL_GPL(serial8250_do_set_termios);

static void serial8250_set_termios(struct uart_port *port, struct ktermios *term,
                                    const struct ktermios *old)
{
    if (port->set_termios) port->set_termios(port, term, old);
    else serial8250_do_set_termios(port, term, old);
}

static const char *serial8250_type(struct uart_port *port)
{
    switch (port->type) {
    case PORT_8250: return "8250";
    case PORT_16450: return "16450";
    case PORT_16550: return "16550";
    case PORT_16550A: return "16550A";
    case PORT_16750: return "16750";
    default: return "unknown";
    }
}

static void serial8250_release_port(struct uart_port *port)
{
    if (port->iotype == UPIO_PORT) release_region(port->iobase, port->mapsize);
    else if (port->mapbase) {
        if ((port->flags & UPF_IOREMAP) && port->membase) {
            iounmap(port->membase);
            port->membase = NULL;
        }
        release_mem_region(port->mapbase, port->mapsize);
    }
}

static int serial8250_request_port(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    if (port->regshift > 28) return -EINVAL;
    if (!port->mapsize) port->mapsize = 8U << port->regshift;
    if (port->iotype == UPIO_PORT) {
        if (!port->iobase || !request_region(port->iobase, port->mapsize, "serial"))
            return -EBUSY;
    } else if (port->mapbase) {
        if (!request_mem_region(port->mapbase, port->mapsize, "serial")) return -EBUSY;
        if (port->flags & UPF_IOREMAP)
            port->membase = ioremap(port->mapbase, port->mapsize);
        if (!port->membase) {
            release_mem_region(port->mapbase, port->mapsize);
            return -ENOMEM;
        }
    } else if (!port->membase) return -EINVAL;

    if (!(port->flags & UPF_FIXED_TYPE)) {
        if (serial_in(up, UART_LSR) == 0xff && !(port->flags & UPF_BUGGY_UART)) goto missing;
        u8 ier = serial_in(up, UART_IER);
        serial_out(up, UART_IER, 0);
        u8 low = serial_in(up, UART_IER) & 0xf;
        serial_out(up, UART_IER, 0xf);
        u8 high = serial_in(up, UART_IER) & 0xf;
        serial_out(up, UART_IER, ier);
        if ((low || high != 0xf) && !(port->flags & UPF_BUGGY_UART)) goto missing;
        serial_out(up, UART_FCR, UART_FCR_ENABLE_FIFO);
        switch (serial_in(up, UART_IIR) & UART_IIR_FIFO_ENABLED) {
        case UART_IIR_FIFO_ENABLED_16550A: port->type = PORT_16550A; break;
        case UART_IIR_FIFO_ENABLED_16550: port->type = PORT_16550; break;
        default: {
            u8 scr = serial_in(up, UART_SCR);
            serial_out(up, UART_SCR, 0x5a);
            port->type = serial_in(up, UART_SCR) == 0x5a ? PORT_16450 : PORT_8250;
            serial_out(up, UART_SCR, scr);
            break;
        }
        }
    }
    serial8250_set_defaults(up);
    serial_out(up, UART_IER, 0);
    serial8250_clear_and_reinit_fifos(up);
    return 0;
missing:
    serial8250_release_port(port);
    return -ENODEV;
}

/** @copydoc serial8250_do_pm */
void serial8250_do_pm(struct uart_port *port, unsigned int state, unsigned int old)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    (void)old;
    if (up->capabilities & UART_CAP_SLEEP)
        serial_out(up, UART_IER, state ? UART_IERX_SLEEP : 0);
}
EXPORT_SYMBOL(serial8250_do_pm);

static void serial8250_pm(struct uart_port *port, unsigned int state, unsigned int old)
{
    if (port->pm) port->pm(port, state, old);
    else serial8250_do_pm(port, state, old);
}

static void serial8250_flush_buffer(struct uart_port *port)
{
    struct uart_8250_port *up = up_to_u8250p(port);
    if (!serial8250_tx_dma_running(up)) return;
    up->dma->tx_running = 0;
    up->dma->tx_size = 0;
    dmaengine_terminate_async(up->dma->txchan);
}

static const struct uart_ops serial8250_pops = {
    .flush_buffer = serial8250_flush_buffer,
    .pm = serial8250_pm,
    .tx_empty = serial8250_tx_empty,
    .set_mctrl = serial8250_set_mctrl, .get_mctrl = serial8250_get_mctrl,
    .stop_tx = serial8250_stop_tx, .start_tx = serial8250_start_tx,
    .stop_rx = serial8250_stop_rx, .start_rx = serial8250_start_rx,
    .enable_ms = serial8250_enable_ms, .break_ctl = serial8250_break_ctl,
    .startup = serial8250_startup, .shutdown = serial8250_shutdown,
    .set_termios = serial8250_set_termios, .type = serial8250_type,
    .release_port = serial8250_release_port, .request_port = serial8250_request_port,
};

void serial8250_init_port(struct uart_8250_port *up)
{
    spin_lock_init(&up->port.lock);
    INIT_LIST_HEAD(&up->list);
    up->port.ops = &serial8250_pops;
    up->cur_iotype = UPIO_UNKNOWN;
    up->lsr_save_mask = UART_LSR_BRK_ERROR_BITS;
}
EXPORT_SYMBOL_GPL(serial8250_init_port);

void serial8250_set_defaults(struct uart_8250_port *up)
{
    struct uart_port *port = &up->port;
    serial8250_set_io_from_upio(port);
    up->cur_iotype = port->iotype;
#ifdef CONFIG_SERIAL_8250_DMA
    if (up->dma) {
        if (!up->dma->tx_dma) up->dma->tx_dma = serial8250_tx_dma;
        if (!up->dma->rx_dma) up->dma->rx_dma = serial8250_rx_dma;
    }
#endif
    if (!port->handle_irq) port->handle_irq = serial8250_default_handle_irq;
    if (!port->type) return;
    if (!port->fifosize)
        port->fifosize = port->type == PORT_16550A ? 16 : port->type == PORT_16750 ? 64 : 1;
    if (!up->tx_loadsz) up->tx_loadsz = port->fifosize;
    if (port->fifosize > 1) {
        up->capabilities |= UART_CAP_FIFO;
        if (!up->fcr) up->fcr = UART_FCR_ENABLE_FIFO | UART_FCR_R_TRIG_10;
    }
}
EXPORT_SYMBOL_GPL(serial8250_set_defaults);

static bool wait_for_xmitr(struct uart_8250_port *up, u16 bits)
{
    for (unsigned int i = 0; i < 100000; ++i) {
        u16 status = serial_lsr_in(up);
        if (status == 0xff) return false;
        if ((status & bits) == bits) return true;
        cpu_relax();
    }
    return false;
}

/* Flush pending runtime records ahead of shutdown output. Polling allows the
 * drain to finish after the IRQ or timer subsystem has stopped. */
static void console_tx_drain(struct uart_8250_port *up)
{
    if (!console_tx_pending(up)) return;
    while (console_tx_pending(up) && wait_for_xmitr(up, UART_LSR_THRE))
        console_tx_fill(up);
    wait_for_xmitr(up, UART_LSR_TEMT);
}

void serial8250_console_write(struct uart_8250_port *up, const char *s, unsigned int count)
{
    unsigned long flags = 0;
    if (!oops_in_progress) uart_port_lock_irqsave(&up->port, &flags);
    else serial_out(up, UART_LCR, up->lcr & ~UART_LCR_DLAB);
    if (!oops_in_progress && serial8250_console_tx_owned(up)) {
        if (READ_ONCE(system_state) == SYSTEM_RUNNING) {
            console_tx_enqueue(s, count);
            u16 status = serial_lsr_in(up);
            if (console_tx_pending(up) && status != 0xff && (status & UART_LSR_THRE))
                console_tx_fill(up);
            if (console_tx_pending(up)) serial8250_set_THRI(up);
            uart_port_unlock_irqrestore(&up->port, flags);
            return;
        }
        console_tx_drain(up);
    }
    serial_out(up, UART_IER, 0);
    bool cr = false;
    while (count && wait_for_xmitr(up, UART_LSR_THRE)) {
        for (unsigned int i = 0; i < up->tx_loadsz && count; ++i) {
            if (*s == '\n' && !cr) {
                serial_out(up, UART_TX, '\r');
                cr = true;
            } else {
                cr = *s == '\r';
                serial_out(up, UART_TX, (u8)*s++);
                --count;
            }
        }
    }
    wait_for_xmitr(up, UART_LSR_TEMT);
    if (!oops_in_progress) {
        serial_out(up, UART_IER, up->ier);
        uart_port_unlock_irqrestore(&up->port, flags);
    }
}
EXPORT_SYMBOL_GPL(serial8250_console_write);
