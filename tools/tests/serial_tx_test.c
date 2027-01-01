/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* Exercise the tty write entry point and 8250 TX start callback independently
 * of device enumeration and the tty line discipline. */
#include "../../drivers/tty/serial/serial_core.c"
#include "../../drivers/tty/serial/8250/8250_port.c"

#define COM1 0x3f8u
#define FIFO_SIZE 16u
#define QUEUE_SIZE 512u

static unsigned char wire[COM1_CONSOLE_TX_SIZE + QUEUE_SIZE + 256];
static size_t wire_length;
static unsigned int fifo_load, wakeups, requests, releases;
static bool fifo_ready = true, auto_drain, absent;
static u8 ier, lcr;
int oops_in_progress;
enum system_states system_state = SYSTEM_BOOTING;

void outb(u8 value, u16 port)
{
    switch (port - COM1) {
    case UART_IER:
        ier = value;
        break;
    case UART_LCR:
        lcr = value;
        break;
    case UART_TX:
        assert(!(lcr & UART_LCR_DLAB));
        assert(fifo_ready && fifo_load < FIFO_SIZE && wire_length < sizeof(wire));
        wire[wire_length++] = value;
        if (++fifo_load == FIFO_SIZE) fifo_ready = false;
        break;
    default:
        break;
    }
}

static void advance_wire(void)
{
    fifo_load = 0;
    fifo_ready = true;
}

u8 inb(u16 port)
{
    if (absent) return 0xff;
    switch (port - COM1) {
    case UART_LSR:
        if (auto_drain) advance_wire();
        return fifo_ready ? UART_LSR_THRE | UART_LSR_TEMT : 0;
    case UART_IIR:
        return fifo_ready && (ier & UART_IER_THRI) ? UART_IIR_THRI : UART_IIR_NO_INT;
    default:
        return 0;
    }
}

/* This fixture models TX only. Reaching the RX and modem paths is a failure. */
size_t __tty_insert_flip_string_flags(struct tty_port *port, const u8 *chars,
                                      const u8 *flags, bool mutable_flags, size_t size)
{
    (void)port; (void)chars; (void)flags; (void)mutable_flags; (void)size;
    assert(!"unexpected receive data");
    return 0;
}

void tty_flip_buffer_push(struct tty_port *port)
{
    (void)port;
    assert(!"unexpected receive notification");
}

int __wake_up(wait_queue_head_t *head, unsigned int mode, int nr, void *key)
{
    (void)head; (void)mode; (void)nr; (void)key;
    assert(!"unexpected modem notification");
    return 0;
}

void tty_port_tty_hangup(struct tty_port *port, bool check_clocal)
{
    (void)port; (void)check_clocal;
    assert(!"unexpected modem hangup");
}

unsigned long copy_from_user(void *to, const void __user *from, unsigned long len)
{
    (void)to; (void)from; (void)len;
    assert(!"the tty write entry point receives a kernel buffer");
    return len;
}

unsigned long copy_to_user(void __user *to, const void *from, unsigned long len)
{
    (void)to; (void)from; (void)len;
    assert(!"the UART writes to the port, not user memory");
    return len;
}

static void write_wakeup(struct tty_port *port)
{
    assert(irqs_disabled() && kfifo_len(&port->xmit_fifo) < WAKEUP_CHARS);
    ++wakeups;
}

static int setup_irq(struct uart_8250_port *up)
{
    assert(!irqs_disabled() && up->port.irq == 4);
    ++requests;
    return 0;
}

static void release_irq(struct uart_8250_port *up)
{
    assert(!irqs_disabled() && up->port.irq == 4 && !ier);
    ++releases;
}

static const struct uart_ops tx_ops = {
    .start_tx = serial8250_start_tx,
    .stop_tx = serial8250_stop_tx,
};
static const struct uart_8250_ops irq_ops = {
    .setup_irq = setup_irq,
    .release_irq = release_irq,
};
static const struct tty_port_client_operations client_ops = {
    .write_wakeup = write_wakeup,
};

static void test_tty_write(struct uart_8250_port *up, struct tty_struct *tty)
{
    u8 bytes[QUEUE_SIZE + FIFO_SIZE + 3];
    for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (u8)i;
    advance_wire();
    assert(uart_write(tty, bytes, QUEUE_SIZE + 1) == QUEUE_SIZE);
    assert(wire_length == FIFO_SIZE && (ier & UART_IER_THRI));
    assert(uart_write_room(tty) == FIFO_SIZE);
    assert(uart_write(tty, bytes + QUEUE_SIZE, sizeof(bytes) - QUEUE_SIZE) == FIFO_SIZE);
    assert(uart_write(tty, bytes + QUEUE_SIZE + FIFO_SIZE, 3) == 0);
    assert(!uart_write_room(tty) && !wakeups);
    assert(!serial8250_default_handle_irq(&up->port));
    assert(uart_chars_in_buffer(tty) == QUEUE_SIZE);

    advance_wire();
    assert(serial8250_default_handle_irq(&up->port));
    assert(uart_write(tty, bytes + QUEUE_SIZE + FIFO_SIZE, 3) == 3);
    while (wire_length < sizeof(bytes)) {
        advance_wire();
        assert(serial8250_default_handle_irq(&up->port));
    }
    assert(wire_length == sizeof(bytes) && !memcmp(wire, bytes, sizeof(bytes)));
    assert(up->port.icount.tx == sizeof(bytes) && wakeups);
    assert(!(ier & UART_IER_THRI) && !uart_chars_in_buffer(tty));
    assert(uart_write_room(tty) == QUEUE_SIZE && !irqs_disabled());

    wire_length = 0;
    advance_wire();
    up->port.hw_stopped = true;
    assert(uart_write(tty, (const u8 *)"\n", 1) == 1);
    assert(wire_length == 0 && !(ier & UART_IER_THRI));
    up->port.hw_stopped = false;
    uart_start(tty);
    assert(wire_length == 1 && wire[0] == '\n' && !(ier & UART_IER_THRI));
}

static void test_console_write(struct uart_8250_port *up)
{
    wire_length = 0;
    auto_drain = true;
    up->ier = UART_IER_RDI | UART_IER_RLSI;
    outb(up->ier, COM1 + UART_IER);
    const char text[] = "012345678901234\nA\0B\r\n";
    const char expected[] = "012345678901234\r\nA\0B\r\n";
    serial8250_console_write(up, text, sizeof(text) - 1);
    assert(wire_length == sizeof(expected) - 1 && !memcmp(wire, expected, wire_length));
    assert(ier == up->ier && !irqs_disabled());

    wire_length = 0;
    unsigned long flags;
    uart_port_lock_irqsave(&up->port, &flags);
    oops_in_progress = 1;
    lcr = up->lcr | UART_LCR_DLAB;
    serial8250_console_write(up, "panic\n", 6);
    assert(wire_length == 7 && !memcmp(wire, "panic\r\n", 7));
    assert(!ier && !(lcr & UART_LCR_DLAB) && irqs_disabled());
    oops_in_progress = 0;
    uart_port_unlock_irqrestore(&up->port, flags);
    auto_drain = false;
}

static void test_buffered_console(struct uart_8250_port *up)
{
    serial8250_console_tx_enable(up, true);
    system_state = SYSTEM_RUNNING;
    wire_length = 0;
    fifo_ready = false;
    char line[256];
    memset(line, 'x', sizeof(line));
    for (unsigned int i = 0; i < COM1_CONSOLE_TX_SIZE / sizeof(line); ++i)
        serial8250_console_write(up, line, sizeof(line));
    serial8250_console_write(up, "overflow\n", 9);
    assert(!wire_length && (ier & UART_IER_THRI) && console_tx.dropped == 1);
    serial8250_stop_tx(&up->port);
    assert(ier & UART_IER_THRI);
    while (ier & UART_IER_THRI) {
        advance_wire();
        assert(serial8250_default_handle_irq(&up->port));
    }
    static const char notice[] = "[serial] transmit queue full, dropped 1 records\r\n";
    assert(wire_length == COM1_CONSOLE_TX_SIZE + sizeof(notice) - 1);
    for (size_t i = 0; i < COM1_CONSOLE_TX_SIZE; ++i) assert(wire[i] == 'x');
    assert(!memcmp(wire + COM1_CONSOLE_TX_SIZE, notice, sizeof(notice) - 1));

    wire_length = 0;
    fifo_ready = false;
    serial8250_console_write(up, "buffered\r", 9);
    serial8250_console_write(up, "\n", 1);
    assert(console_tx.count == 10 && !wire_length);
    auto_drain = true;
    system_state = SYSTEM_RESTART;
    serial8250_console_write(up, "restart\n", 8);
    assert(wire_length == 19 && !memcmp(wire, "buffered\r\nrestart\r\n", 19));
    serial8250_console_tx_disable(up);
    auto_drain = false;
}

int main(void)
{
    u8 xmit[QUEUE_SIZE];
    struct uart_state state = { .port = { .xmit_buf = xmit, .client_ops = &client_ops } };
    struct uart_8250_port up = {
        .port = { .iobase = COM1, .iotype = UPIO_PORT, .irq = 4, .ops = &tx_ops, .state = &state },
        .tx_loadsz = FIFO_SIZE,
        .capabilities = UART_CAP_FIFO,
        .ops = &irq_ops,
    };
    struct tty_struct tty = { .port = &state.port, .driver_data = &state };
    state.uart_port = &up.port;
    state.port.tty = &tty;
    spin_lock_init(&up.port.lock);
    serial8250_set_io_from_upio(&up.port);
    assert(kfifo_init(&state.port.xmit_fifo, xmit, sizeof(xmit)) == 0);

    absent = true;
    assert(serial8250_do_startup(&up.port) == -ENODEV && !requests);
    absent = false;
    assert(serial8250_do_startup(&up.port) == 0 && requests == 1);
    test_tty_write(&up, &tty);
    test_console_write(&up);
    test_buffered_console(&up);
    serial8250_do_shutdown(&up.port);
    assert(releases == 1 && !ier && !up.port.x_char);
    puts("PASS 8250 startup, tty TX ordering and backpressure, IRQ drain, console CR/LF, panic and shutdown");
    return 0;
}
