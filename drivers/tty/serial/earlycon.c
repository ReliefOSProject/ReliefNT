/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/console.h>
#include <linux/io.h>
#include <linux/kstrtox.h>
#include <linux/serial_core.h>
#include <linux/string.h>
#include <asm/serial.h>
#include "8250/8250.h"

static struct earlycon_device early_console_dev;
struct console early_serial8250_console = {
    .name = "uart8250", .index = 0, .flags = CON_BOOT | CON_PRINTBUFFER,
    .data = &early_console_dev,
};

int uart_parse_earlycon(char *p, unsigned char *iotype, resource_size_t *addr, char **options)
{
    if (!p || !iotype || !addr || !options) return -EINVAL;
    if (!strncmp(p, "io,", 3)) { *iotype = UPIO_PORT; p += 3; }
    else if (!strncmp(p, "mmio,", 5)) { *iotype = UPIO_MEM; p += 5; }
    else if (!strncmp(p, "mmio32,", 7)) { *iotype = UPIO_MEM32; p += 7; }
    else if (!strncmp(p, "mmio32be,", 9)) { *iotype = UPIO_MEM32BE; p += 9; }
    else if (!strncmp(p, "0x", 2)) *iotype = UPIO_MEM;
    else return -EINVAL;
    char text[24];
    unsigned int len = 0;
    while (p[len] && p[len] != ',') {
        if (len + 1 >= sizeof(text)) return -EINVAL;
        text[len] = p[len];
        ++len;
    }
    text[len] = 0;
    unsigned long long base;
    if (kstrtoull(text, 0, &base) || !base) return -EINVAL;
    *addr = base;
    *options = p[len] ? p + len + 1 : NULL;
    return 0;
}

int setup_earlycon(char *buf)
{
    if (!buf || !*buf) return -EINVAL;
    if (console_is_registered(&early_serial8250_console)) return -EALREADY;
    if (!strncmp(buf, "uart8250,", 9)) buf += 9;
    else if (!strncmp(buf, "uart,", 5)) buf += 5;
    else return -ENOENT;
    struct earlycon_device *dev = &early_console_dev;
    struct uart_port *port = &dev->port;
    resource_size_t base;
    char *options;
    int rc = uart_parse_earlycon(buf, &port->iotype, &base, &options);
    if (rc) return rc;
    if (port->iotype == UPIO_PORT) {
        if (base > 0xfff8) return -EINVAL;
        port->iobase = base;
    } else {
        port->mapbase = base;
        port->regshift = port->iotype == UPIO_MEM ? 0 : 2;
        port->membase = ioremap(base, 8U << port->regshift);
        if (!port->membase) return -ENOMEM;
    }
    port->uartclk = BASE_BAUD * 16;
    spin_lock_init(&port->lock);
    dev->con = &early_serial8250_console;
    if (options) {
        strscpy(dev->options, options, sizeof(dev->options));
        for (const char *p = options; *p >= '0' && *p <= '9'; ++p) {
            if (dev->baud > 10000000) break;
            dev->baud = dev->baud * 10 + *p - '0';
        }
    }
    rc = early_serial8250_setup(dev, options);
    if (!rc) register_console(dev->con);
    else if (port->membase) iounmap(port->membase);
    return rc;
}
