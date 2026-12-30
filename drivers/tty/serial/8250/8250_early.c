/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include "8250.h"

static void early_serial8250_putc(struct uart_port *port, unsigned char c)
{
    for (unsigned int i = 0; i < 100000; ++i) {
        if (serial_port_in(port, UART_LSR) & UART_LSR_THRE) {
            serial_port_out(port, UART_TX, c);
            break;
        }
        cpu_relax();
    }
}

static void early_serial8250_write(struct console *con, const char *s, unsigned int count)
{
    struct earlycon_device *dev = con->data;
    uart_console_write(&dev->port, s, count, early_serial8250_putc);
}

int early_serial8250_setup(struct earlycon_device *device, const char *options)
{
    (void)options;
    struct uart_port *port = &device->port;
    serial8250_set_io_from_upio(port);
    if (serial_port_in(port, UART_LSR) == 0xff) return -ENODEV;
    serial_port_out(port, UART_IER, 0);
    if (device->baud) {
        unsigned int div = uart_get_divisor(port, device->baud);
        if (!div || div > 0xffff) return -EINVAL;
        serial_port_out(port, UART_LCR, UART_LCR_DLAB | UART_LCR_WLEN8);
        serial_port_out(port, UART_DLL, div & 0xff);
        serial_port_out(port, UART_DLM, div >> 8);
        serial_port_out(port, UART_LCR, UART_LCR_WLEN8);
        serial_port_out(port, UART_FCR, 0);
        serial_port_out(port, UART_MCR, UART_MCR_DTR | UART_MCR_RTS);
    }
    device->con->write = early_serial8250_write;
    return 0;
}
