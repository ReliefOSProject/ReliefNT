/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _8250_H
#define _8250_H
#include <linux/serial_8250.h>
#include <linux/console.h>
#include <linux/dmaengine.h>

struct uart_8250_dma {
    int (*tx_dma)(struct uart_8250_port *);
    int (*rx_dma)(struct uart_8250_port *);
    void (*prepare_tx_dma)(struct uart_8250_port *);
    void (*prepare_rx_dma)(struct uart_8250_port *);
    dma_filter_fn fn;
    void *rx_param, *tx_param;
    struct dma_slave_config rxconf, txconf;
    struct dma_chan *rxchan, *txchan;
    phys_addr_t rx_dma_addr, tx_dma_addr;
    dma_addr_t rx_addr, tx_addr;
    dma_cookie_t rx_cookie, tx_cookie;
    void *rx_buf;
    size_t rx_size, tx_size;
    unsigned char tx_running, tx_err, rx_running;
};

#ifdef CONFIG_SERIAL_8250_DMA
int serial8250_request_dma(struct uart_8250_port *up);
void serial8250_release_dma(struct uart_8250_port *up);
int serial8250_tx_dma(struct uart_8250_port *up);
int serial8250_rx_dma(struct uart_8250_port *up);
void serial8250_rx_dma_flush(struct uart_8250_port *up);
#else
static inline int serial8250_request_dma(struct uart_8250_port *up)
{ (void)up; return -ENODEV; }
static inline void serial8250_release_dma(struct uart_8250_port *up) { (void)up; }
static inline void serial8250_rx_dma_flush(struct uart_8250_port *up) { (void)up; }
#endif

#define UART_CAP_FIFO BIT(8)
#define UART_CAP_SLEEP BIT(10)
#define UART_CAP_IRDA BIT(16)
#define UART_CAP_NOTEMT BIT(18)
#define UART_CAP_AFE BIT(11)
#define UART_BUG_TXEN BIT(1)

static inline unsigned int serial_in(struct uart_8250_port *up, int offset)
{
    return serial_port_in(&up->port, offset);
}
static inline void serial_out(struct uart_8250_port *up, int offset, int value)
{
    serial_port_out(&up->port, offset, value);
}
static inline bool serial8250_set_THRI(struct uart_8250_port *up)
{
    if (up->ier & UART_IER_THRI) return false;
    up->ier |= UART_IER_THRI;
    serial_out(up, UART_IER, up->ier);
    return true;
}
static inline bool serial8250_clear_THRI(struct uart_8250_port *up)
{
    if (!(up->ier & UART_IER_THRI)) return false;
    up->ier &= ~UART_IER_THRI;
    serial_out(up, UART_IER, up->ier);
    return true;
}
static inline bool serial8250_tx_dma_running(struct uart_8250_port *up)
{ return up->dma && up->dma->tx_running; }
static inline u16 serial_lsr_in(struct uart_8250_port *up)
{
    u16 status = serial_in(up, UART_LSR) | up->lsr_saved_flags;
    up->lsr_saved_flags = status & up->lsr_save_mask;
    return status;
}
void serial8250_clear_and_reinit_fifos(struct uart_8250_port *up);
void serial8250_set_io_from_upio(struct uart_port *port);
bool serial8250_console_tx_owned(struct uart_8250_port *up);
void serial8250_console_tx_enable(struct uart_8250_port *up, bool routed);
void serial8250_console_tx_disable(struct uart_8250_port *up);
extern struct console early_serial8250_console;
int early_serial8250_setup(struct earlycon_device *device, const char *options);
#endif
