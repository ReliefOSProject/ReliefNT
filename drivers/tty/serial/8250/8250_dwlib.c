/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/io.h>
#include "8250_dwlib.h"

#define DW_UART_DLF 0xc0
#define DW_UART_CPR 0xf4
#define DW_UART_UCV 0xf8
#define DW_UART_CPR_AFCE_MODE BIT(4)
#define DW_UART_CPR_SIR_MODE BIT(6)
#define DW_UART_LSR_ADDR_RCVD BIT(8)

static u32 dw8250_readl_ext(struct uart_port *port, unsigned int reg)
{
    u32 value = readl(port->membase + reg);
    return port->iotype == UPIO_MEM32BE ? __builtin_bswap32(value) : value;
}

static void dw8250_writel_ext(struct uart_port *port, unsigned int reg, u32 value)
{
    if (port->iotype == UPIO_MEM32BE) value = __builtin_bswap32(value);
    writel(value, port->membase + reg);
}

static unsigned int dw8250_get_divisor(struct uart_port *port, unsigned int baud, unsigned int *frac)
{
    struct dw8250_port_data *data = port->private_data;
    u64 base = 16ULL * baud;
    u64 fixed = (((u64)port->uartclk << data->dlf_size) + base / 2) / base;
    *frac = fixed & (BIT(data->dlf_size) - 1);
    return fixed >> data->dlf_size;
}

static void dw8250_set_divisor(struct uart_port *port, unsigned int baud,
                               unsigned int quot, unsigned int frac)
{
    dw8250_writel_ext(port, DW_UART_DLF, frac);
    serial8250_do_set_divisor(port, baud, quot);
}

void dw8250_do_set_termios(struct uart_port *port, struct ktermios *termios,
                            const struct ktermios *old)
{
    port->status &= ~UPSTAT_AUTOCTS;
    if (termios->c_cflag & CRTSCTS) port->status |= UPSTAT_AUTOCTS;
    serial8250_do_set_termios(port, termios, old);
    port->read_status_mask |= DW_UART_LSR_ADDR_RCVD;
    port->ignore_status_mask |= DW_UART_LSR_ADDR_RCVD;
}
EXPORT_SYMBOL_GPL(dw8250_do_set_termios);

/** @brief Probe the fractional latch and discover the implemented FIFO depth. */
void dw8250_setup_port(struct uart_port *port)
{
    struct dw8250_port_data *data = port->private_data;
    struct uart_8250_port *up = up_to_u8250p(port);
    up->capabilities |= UART_CAP_NOTEMT;
    if (port->mapsize < DW_UART_UCV + sizeof(u32)) return;

    u32 saved = dw8250_readl_ext(port, DW_UART_DLF);
    dw8250_writel_ext(port, DW_UART_DLF, ~0U);
    u32 mask = dw8250_readl_ext(port, DW_UART_DLF);
    dw8250_writel_ext(port, DW_UART_DLF, saved);
    if (mask && mask != ~0U) {
        data->dlf_size = 32 - __builtin_clz(mask);
        port->get_divisor = dw8250_get_divisor;
        port->set_divisor = dw8250_set_divisor;
    }
    u32 version = dw8250_readl_ext(port, DW_UART_UCV);
    if (!version || version == ~0U) return;
    u32 cpr = dw8250_readl_ext(port, DW_UART_CPR) ?: data->cpr_value;
    if (cpr == ~0U) return;
    unsigned int depth = ((cpr >> 16) & 0xff) * 16;
    if (depth) {
        port->type = PORT_16550A;
        port->flags |= UPF_FIXED_TYPE;
        port->fifosize = depth;
        up->capabilities |= UART_CAP_FIFO;
    }
    if (cpr & DW_UART_CPR_AFCE_MODE) up->capabilities |= UART_CAP_AFE;
    if (cpr & DW_UART_CPR_SIR_MODE) up->capabilities |= UART_CAP_IRDA;
}
EXPORT_SYMBOL_GPL(dw8250_setup_port);
