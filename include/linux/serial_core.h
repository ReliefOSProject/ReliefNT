/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LINUX_SERIAL_CORE_H
#define LINUX_SERIAL_CORE_H
#include <linux/console.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/tty.h>
#include <uapi/linux/serial_core.h>

struct uart_port;
struct uart_ops {
    unsigned int (*tx_empty)(struct uart_port *);
    void (*set_mctrl)(struct uart_port *, unsigned int);
    unsigned int (*get_mctrl)(struct uart_port *);
    void (*stop_tx)(struct uart_port *);
    void (*start_tx)(struct uart_port *);
    void (*throttle)(struct uart_port *);
    void (*unthrottle)(struct uart_port *);
    void (*send_xchar)(struct uart_port *, char);
    void (*stop_rx)(struct uart_port *);
    void (*start_rx)(struct uart_port *);
    void (*enable_ms)(struct uart_port *);
    void (*break_ctl)(struct uart_port *, int);
    int (*startup)(struct uart_port *);
    void (*shutdown)(struct uart_port *);
    void (*flush_buffer)(struct uart_port *);
    void (*set_termios)(struct uart_port *, struct ktermios *, const struct ktermios *);
    void (*set_ldisc)(struct uart_port *, struct ktermios *);
    void (*pm)(struct uart_port *, unsigned int, unsigned int);
    const char *(*type)(struct uart_port *);
    void (*release_port)(struct uart_port *);
    int (*request_port)(struct uart_port *);
    void (*config_port)(struct uart_port *, int);
    int (*verify_port)(struct uart_port *, struct serial_struct *);
    int (*ioctl)(struct uart_port *, unsigned int, unsigned long);
};

struct uart_icount {
    u32 cts, dsr, rng, dcd, rx, tx, frame, overrun, parity, brk, buf_overrun;
};
typedef u64 upf_t;
typedef unsigned int upstat_t;
#define UPSTAT_CTS_ENABLE BIT(0)
#define UPSTAT_DCD_ENABLE BIT(1)
#define UPSTAT_AUTORTS BIT(2)
#define UPSTAT_AUTOCTS BIT(3)
#define UPSTAT_AUTOXOFF BIT(4)
#define UPSTAT_SYNC_FIFO BIT(5)
#define UART_CONFIG_TYPE (1 << 0)
#define UART_CONFIG_IRQ (1 << 1)
#define UART_XMIT_SIZE PAGE_SIZE
#define WAKEUP_CHARS 256
#define UPIO_UNKNOWN ((unsigned char)~0U)
#define UPIO_PORT SERIAL_IO_PORT
#define UPIO_HUB6 SERIAL_IO_HUB6
#define UPIO_MEM SERIAL_IO_MEM
#define UPIO_MEM32 SERIAL_IO_MEM32
#define UPIO_MEM32BE SERIAL_IO_MEM32BE
#define UPIO_MEM16 SERIAL_IO_MEM16
#define UPIO_AU SERIAL_IO_AU
#define UPIO_TSI SERIAL_IO_TSI
#define UPF_SKIP_TEST ((upf_t)ASYNC_SKIP_TEST)
#define UPF_AUTO_IRQ ((upf_t)ASYNC_AUTO_IRQ)
#define UPF_LOW_LATENCY ((upf_t)ASYNC_LOW_LATENCY)
#define UPF_BUGGY_UART ((upf_t)ASYNC_BUGGY_UART)
#define UPF_SHARE_IRQ BIT_ULL(24)
#define UPF_FIXED_TYPE BIT_ULL(27)
#define UPF_BOOT_AUTOCONF BIT_ULL(28)
#define UPF_FIXED_PORT BIT_ULL(29)
#define UPF_DEAD BIT_ULL(30)
#define UPF_IOREMAP BIT_ULL(31)

struct uart_port {
    spinlock_t lock;
    unsigned long iobase;
    unsigned char __iomem *membase;
    unsigned int (*serial_in)(struct uart_port *, int);
    void (*serial_out)(struct uart_port *, int, int);
    void (*set_termios)(struct uart_port *, struct ktermios *, const struct ktermios *);
    void (*set_ldisc)(struct uart_port *, struct ktermios *);
    unsigned int (*get_mctrl)(struct uart_port *);
    void (*set_mctrl)(struct uart_port *, unsigned int);
    unsigned int (*get_divisor)(struct uart_port *, unsigned int, unsigned int *);
    void (*set_divisor)(struct uart_port *, unsigned int, unsigned int, unsigned int);
    int (*startup)(struct uart_port *);
    void (*shutdown)(struct uart_port *);
    void (*throttle)(struct uart_port *);
    void (*unthrottle)(struct uart_port *);
    int (*handle_irq)(struct uart_port *);
    void (*pm)(struct uart_port *, unsigned int, unsigned int);
    void (*handle_break)(struct uart_port *);
    int (*rs485_config)(struct uart_port *, struct ktermios *, struct serial_rs485 *);
    int (*iso7816_config)(struct uart_port *, struct serial_iso7816 *);
    unsigned int ctrl_id, port_id, irq;
    unsigned long irqflags;
    unsigned int uartclk, fifosize;
    unsigned char x_char, regshift, iotype;
    unsigned int read_status_mask, ignore_status_mask;
    struct uart_state *state;
    struct uart_icount icount;
    struct console *cons;
    upf_t flags;
    upstat_t status;
    int hw_stopped;
    unsigned int mctrl, frame_time, type;
    const struct uart_ops *ops;
    unsigned int custom_divisor, line, minor;
    resource_size_t mapbase, mapsize;
    struct device *dev;
    struct serial_port_device *port_dev;
    unsigned char hub6, suspended, has_sysrq;
    const char *name;
    const struct attribute_group **tty_groups;
    struct serial_rs485 rs485, rs485_supported;
    struct serial_iso7816 iso7816;
    void *private_data;
};

struct earlycon_device {
    struct console *con;
    struct uart_port port;
    char options[16];
    unsigned int baud;
};

enum uart_pm_state {
    UART_PM_STATE_ON = 0, UART_PM_STATE_OFF = 3, UART_PM_STATE_UNDEFINED,
};
struct uart_state {
    struct tty_port port;
    enum uart_pm_state pm_state;
    atomic_t refcount;
    wait_queue_head_t remove_wait;
    struct uart_port *uart_port;
};

struct uart_driver {
    struct module *owner;
    const char *driver_name, *dev_name;
    int major, minor, nr;
    struct console *cons;
    struct uart_state *state;
    struct tty_driver *tty_driver;
};

static inline unsigned int serial_port_in(struct uart_port *up, int offset)
{
    return up->serial_in(up, offset);
}
static inline void serial_port_out(struct uart_port *up, int offset, int value)
{
    up->serial_out(up, offset, value);
}
static inline void uart_port_lock(struct uart_port *up) { spin_lock(&up->lock); }
static inline void uart_port_unlock(struct uart_port *up) { spin_unlock(&up->lock); }
static inline void uart_port_lock_irqsave(struct uart_port *up, unsigned long *flags)
{
    spin_lock_irqsave(&up->lock, *flags);
}
static inline void uart_port_unlock_irqrestore(struct uart_port *up, unsigned long flags)
{
    spin_unlock_irqrestore(&up->lock, flags);
}
static inline unsigned int uart_fifo_get(struct uart_port *up, unsigned char *ch)
{
    unsigned int n = kfifo_get(&up->state->port.xmit_fifo, ch);
    up->icount.tx += n;
    return n;
}
static inline void uart_xmit_advance(struct uart_port *up, unsigned int chars)
{
    kfifo_skip_count(&up->state->port.xmit_fifo, chars);
    up->icount.tx += chars;
}
static inline int uart_tx_stopped(struct uart_port *port)
{
    struct tty_struct *tty = port->state->port.tty;
    return port->hw_stopped || (tty && (tty->flow.stopped || tty->flow.tco_stopped));
}
static inline unsigned long uart_fifo_timeout(struct uart_port *port)
{
    u64 ns = (u64)port->frame_time * port->fifosize + 20000000;
    return (ns * HZ + 999999999) / 1000000000;
}

static inline unsigned long uart_poll_timeout(struct uart_port *port)
{
    unsigned long timeout = uart_fifo_timeout(port);
    return timeout > 6 ? timeout / 2 - 2 : 1;
}
static inline bool uart_console(const struct uart_port *port)
{
    return port->cons && port->cons->index == (int)port->line;
}
static inline bool uart_console_registered(struct uart_port *port)
{
    return uart_console(port) && console_is_registered(port->cons);
}

struct tty_driver *uart_console_device(struct console *co, int *index);
void uart_parse_options(const char *options, int *baud, int *parity, int *bits, int *flow);
int uart_set_options(struct uart_port *port, struct console *co, int baud,
                     int parity, int bits, int flow);
int uart_parse_earlycon(char *p, unsigned char *iotype, resource_size_t *addr, char **options);
int uart_register_driver(struct uart_driver *reg);
void uart_unregister_driver(struct uart_driver *reg);
/// Read a UART's firmware properties and obtain its first IRQ.
int uart_read_port_properties(struct uart_port *port);
/// Validate register layout and allow a polling-only port.
int uart_read_and_validate_port_properties(struct uart_port *port);
int uart_add_one_port(struct uart_driver *reg, struct uart_port *port);
void uart_remove_one_port(struct uart_driver *reg, struct uart_port *port);
void uart_write_wakeup(struct uart_port *port);
void uart_update_timeout(struct uart_port *port, unsigned int cflag, unsigned int baud);
unsigned int uart_get_baud_rate(struct uart_port *port, struct ktermios *termios,
                                const struct ktermios *old, unsigned int min, unsigned int max);
unsigned int uart_get_divisor(struct uart_port *port, unsigned int baud);
void uart_insert_char(struct uart_port *port, unsigned int status, unsigned int overrun,
                       unsigned int ch, unsigned int flag);
void uart_console_write(struct uart_port *port, const char *s, unsigned int count,
                         void (*putchar)(struct uart_port *, unsigned char));
void uart_handle_cts_change(struct uart_port *port, bool active);
void uart_handle_dcd_change(struct uart_port *port, bool active);
int uart_match_port(const struct uart_port *p1, const struct uart_port *p2);
#endif
