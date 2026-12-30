/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SERIAL_8250_H
#define _LINUX_SERIAL_8250_H
#include <linux/serial_core.h>
#include <linux/serial_reg.h>
#include <linux/timer.h>

struct uart_8250_port;
struct plat_serial8250_port {
    unsigned long iobase;
    void __iomem *membase;
    resource_size_t mapbase, mapsize;
    unsigned int uartclk, irq;
    unsigned long irqflags;
    void *private_data;
    unsigned char regshift, iotype, hub6, has_sysrq;
    unsigned int type;
    upf_t flags;
    unsigned int (*serial_in)(struct uart_port *, int);
    void (*serial_out)(struct uart_port *, int, int);
    u32 (*dl_read)(struct uart_8250_port *);
    void (*dl_write)(struct uart_8250_port *, u32);
    void (*set_termios)(struct uart_port *, struct ktermios *, const struct ktermios *);
    void (*pm)(struct uart_port *, unsigned int, unsigned int);
    int (*handle_irq)(struct uart_port *);
    void (*handle_break)(struct uart_port *);
};

struct uart_8250_ops {
    int (*setup_irq)(struct uart_8250_port *);
    void (*release_irq)(struct uart_8250_port *);
    void (*setup_timer)(struct uart_8250_port *);
};

struct uart_8250_port {
    struct uart_port port;
    struct timer_list timer;
    struct list_head list;
    unsigned int capabilities, bugs, tx_loadsz;
    unsigned char acr, fcr, ier, lcr, mcr, cur_iotype;
    unsigned int rpm_tx_active;
    unsigned char canary, probe;
    struct mctrl_gpios *gpios;
    u16 lsr_saved_flags, lsr_save_mask;
    unsigned char msr_saved_flags;
    struct uart_8250_dma *dma;
    const struct uart_8250_ops *ops;
    u32 (*dl_read)(struct uart_8250_port *);
    void (*dl_write)(struct uart_8250_port *, u32);
    struct uart_8250_em485 *em485;
};

static inline struct uart_8250_port *up_to_u8250p(struct uart_port *port)
{
    return container_of(port, struct uart_8250_port, port);
}

int serial8250_register_8250_port(const struct uart_8250_port *port);
void serial8250_unregister_port(int line);
struct uart_8250_port *serial8250_get_port(int line);
void serial8250_init_port(struct uart_8250_port *up);
void serial8250_set_defaults(struct uart_8250_port *up);
void serial8250_do_set_termios(struct uart_port *port, struct ktermios *term,
                               const struct ktermios *old);
/// Program the sleep bit of UARTs that support IER sleep mode.
void serial8250_do_pm(struct uart_port *port, unsigned int state, unsigned int old);
void serial8250_do_set_mctrl(struct uart_port *port, unsigned int mctrl);
unsigned int serial8250_do_get_mctrl(struct uart_port *port);
void serial8250_do_set_divisor(struct uart_port *port, unsigned int baud,
                               unsigned int quot);
int serial8250_do_startup(struct uart_port *port);
void serial8250_do_shutdown(struct uart_port *port);
int serial8250_handle_irq(struct uart_port *port, unsigned int iir);
u16 serial8250_rx_chars(struct uart_8250_port *up, u16 lsr);
void serial8250_read_char(struct uart_8250_port *up, u16 lsr);
void serial8250_tx_chars(struct uart_8250_port *up);
unsigned int serial8250_modem_status(struct uart_8250_port *up);
void serial8250_console_write(struct uart_8250_port *up, const char *s, unsigned int count);
#endif
