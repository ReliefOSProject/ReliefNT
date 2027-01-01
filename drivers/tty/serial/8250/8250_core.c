/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/serial.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/major.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "8250.h"

#define UART_NR CONFIG_SERIAL_8250_NR_UARTS
#define PASS_LIMIT 512
static struct uart_8250_port serial8250_ports[UART_NR];
static DEFINE_MUTEX(serial_mutex);
static struct uart_driver serial8250_reg;

struct irq_info {
    struct list_head node, ports;
    spinlock_t lock;
    unsigned int irq;
};
static LIST_HEAD(irq_list);
static DEFINE_MUTEX(irq_mutex);

struct uart_8250_port *serial8250_get_port(int line)
{
    if ((unsigned int)line >= UART_NR) return NULL;
    return &serial8250_ports[line];
}
EXPORT_SYMBOL_GPL(serial8250_get_port);

/* An edge-triggered ISA line may be asserted by several UARTs. Revisit
 * every member until all of them have deasserted, with a stuck-IRQ bound. */
static irqreturn_t serial8250_interrupt(int irq, void *data)
{
    (void)irq;
    struct irq_info *info = data;
    bool handled = false;
    unsigned long flags;
    spin_lock_irqsave(&info->lock, flags);
    for (unsigned int pass = 0; pass < PASS_LIMIT; ++pass) {
        bool pending = false;
        struct uart_8250_port *up;
        list_for_each_entry(up, &info->ports, list) {
            if (up->port.handle_irq(&up->port)) pending = true;
        }
        if (!pending) break;
        handled = true;
    }
    spin_unlock_irqrestore(&info->lock, flags);
    return handled ? IRQ_HANDLED : IRQ_NONE;
}

static int serial_link_irq_chain(struct uart_8250_port *up)
{
    struct irq_info *info;
    unsigned long flags;
    mutex_lock(&irq_mutex);
    if (!list_empty(&up->list)) {
        mutex_unlock(&irq_mutex);
        return 0;
    }
    list_for_each_entry(info, &irq_list, node) {
        if (info->irq == up->port.irq) goto link;
    }
    info = kzalloc(sizeof(*info), GFP_KERNEL);
    if (!info) { mutex_unlock(&irq_mutex); return -ENOMEM; }
    info->irq = up->port.irq;
    spin_lock_init(&info->lock);
    INIT_LIST_HEAD(&info->ports);
    unsigned long irqflags = up->port.irqflags;
    if (up->port.flags & UPF_SHARE_IRQ) irqflags |= IRQF_SHARED;
    int rc = request_irq(info->irq, serial8250_interrupt, irqflags, "serial", info);
    if (rc) {
        kfree(info);
        mutex_unlock(&irq_mutex);
        return rc;
    }
    list_add_tail(&info->node, &irq_list);
link:
    spin_lock_irqsave(&info->lock, flags);
    list_add_tail(&up->list, &info->ports);
    spin_unlock_irqrestore(&info->lock, flags);
    mutex_unlock(&irq_mutex);
    return 0;
}

static void serial_unlink_irq_chain(struct uart_8250_port *up)
{
    struct irq_info *info;
    mutex_lock(&irq_mutex);
    if (list_empty(&up->list)) goto out;
    list_for_each_entry(info, &irq_list, node) {
        if (info->irq != up->port.irq) continue;
        unsigned long flags;
        spin_lock_irqsave(&info->lock, flags);
        list_del_init(&up->list);
        bool empty = list_empty(&info->ports);
        spin_unlock_irqrestore(&info->lock, flags);
        if (empty) {
            free_irq(info->irq, info);
            list_del(&info->node);
            kfree(info);
        }
        break;
    }
out:
    mutex_unlock(&irq_mutex);
}

static void serial8250_timeout(struct timer_list *timer)
{
    struct uart_8250_port *up = from_timer(up, timer, timer);
    up->port.handle_irq(&up->port);
    if (serial8250_console_tx_owned(up)) {
        /* The ISA IRQ normally drains the queue. Keep polling available on
         * firmware that omits or misroutes serial interrupts. */
        mod_timer(&up->timer, jiffies + 1);
        return;
    }
    mod_timer(&up->timer, jiffies + uart_poll_timeout(&up->port));
}

static void univ8250_setup_timer(struct uart_8250_port *up)
{
    if (!up->port.irq) mod_timer(&up->timer, jiffies + uart_poll_timeout(&up->port));
}

static int univ8250_setup_irq(struct uart_8250_port *up)
{
    if (up->port.irq) return serial_link_irq_chain(up);
    up->ops->setup_timer(up);
    return 0;
}

static void univ8250_release_irq(struct uart_8250_port *up)
{
    if (serial8250_console_tx_owned(up)) return;
    timer_delete_sync(&up->timer);
    if (up->port.irq) serial_unlink_irq_chain(up);
}

static const struct uart_8250_ops univ8250_driver_ops = {
    .setup_irq = univ8250_setup_irq,
    .release_irq = univ8250_release_irq,
    .setup_timer = univ8250_setup_timer,
};

static void univ8250_console_write(struct console *co, const char *s, unsigned int count)
{
    struct uart_8250_port *up = serial8250_get_port(co->index);
    if (up && up->port.state) serial8250_console_write(up, s, count);
}

static int univ8250_console_setup(struct console *co, char *options)
{
    struct uart_8250_port *up = serial8250_get_port(co->index);
    if (!up || !up->port.state) return -ENODEV;
    int baud = 115200, bits = 8, parity = 'n', flow = 'n';
    if (options) uart_parse_options(options, &baud, &parity, &bits, &flow);
    return uart_set_options(&up->port, co, baud, parity, bits, flow);
}

static struct console univ8250_console = {
    .name = "ttyS", .index = 0, .flags = CON_PRINTBUFFER | CON_ANYTIME,
    .write = univ8250_console_write, .device = uart_console_device,
    .setup = univ8250_console_setup, .data = &serial8250_reg,
};

static struct uart_driver serial8250_reg = {
    .owner = THIS_MODULE, .driver_name = "serial", .dev_name = "ttyS",
    .major = TTY_MAJOR, .minor = 64, .nr = UART_NR, .cons = &univ8250_console,
};

static int serial8250_find_match_or_unused(const struct uart_port *port)
{
    int unused = -ENOSPC;
    for (int i = 0; i < UART_NR; ++i) {
        struct uart_port *cur = &serial8250_ports[i].port;
        if (cur->state && uart_match_port(cur, port)) return i;
        if (!cur->state && unused < 0) unused = i;
    }
    if (port->line < UART_NR && !serial8250_ports[port->line].port.state) return port->line;
    return unused;
}

static void serial8250_remove_one_port(struct uart_8250_port *up)
{
    if (uart_console_registered(&up->port)) unregister_console(up->port.cons);
    bool console_tx = serial8250_console_tx_owned(up);
    if (console_tx) {
        serial8250_console_tx_disable(up);
        timer_shutdown_sync(&up->timer);
        if (up->port.irq) serial_unlink_irq_chain(up);
    }
    uart_remove_one_port(&serial8250_reg, &up->port);
    timer_shutdown_sync(&up->timer);
}

int serial8250_register_8250_port(const struct uart_8250_port *template)
{
    if (!template || !template->port.uartclk || !template->port.dev) return -EINVAL;
    mutex_lock(&serial_mutex);
    int line = serial8250_find_match_or_unused(&template->port);
    if (line < 0) goto out;
    struct uart_8250_port *up = &serial8250_ports[line];
    if (up->port.state) serial8250_remove_one_port(up);
    *up = *template;
    up->port.line = line;
    up->port.state = NULL;
    up->port.port_dev = NULL;
    serial8250_init_port(up);
    if (!up->ops) up->ops = &univ8250_driver_ops;
    timer_setup(&up->timer, serial8250_timeout, 0);
    serial8250_set_defaults(up);
    int rc = uart_add_one_port(&serial8250_reg, &up->port);
    if (rc) { line = rc; goto out; }
    if (uart_console(&up->port)) register_console(up->port.cons);
    if (uart_console_registered(&up->port) && up->ops == &univ8250_driver_ops &&
        up->port.iotype == UPIO_PORT && up->port.iobase == 0x3f8 &&
        !template->port.handle_irq) {
        bool routed = up->port.irq && !serial_link_irq_chain(up);
        serial8250_console_tx_enable(up, routed);
        mod_timer(&up->timer, jiffies + 1);
    }
out:
    mutex_unlock(&serial_mutex);
    return line;
}
EXPORT_SYMBOL(serial8250_register_8250_port);

void serial8250_unregister_port(int line)
{
    struct uart_8250_port *up = serial8250_get_port(line);
    if (!up) return;
    mutex_lock(&serial_mutex);
    if (up->port.state) serial8250_remove_one_port(up);
    mutex_unlock(&serial_mutex);
}
EXPORT_SYMBOL(serial8250_unregister_port);

static int serial8250_probe(struct platform_device *pdev)
{
    struct plat_serial8250_port *p = dev_get_platdata(&pdev->dev);
    if (!p) return -ENODEV;
    unsigned int found = 0;
    int rc = -ENODEV;
    for (unsigned int i = 0; p->flags && i < UART_NR; ++i, ++p) {
        struct uart_8250_port uart = {
            .port = {
                .dev = &pdev->dev, .line = i, .iobase = p->iobase, .membase = p->membase,
                .mapbase = p->mapbase, .mapsize = p->mapsize, .uartclk = p->uartclk,
                .irq = p->irq, .irqflags = p->irqflags, .flags = p->flags,
                .regshift = p->regshift, .iotype = p->iotype, .hub6 = p->hub6,
                .type = p->type, .has_sysrq = p->has_sysrq, .private_data = p->private_data,
                .serial_in = p->serial_in, .serial_out = p->serial_out,
                .handle_irq = p->handle_irq, .handle_break = p->handle_break,
                .set_termios = p->set_termios, .pm = p->pm,
            },
            .dl_read = p->dl_read, .dl_write = p->dl_write,
        };
        rc = serial8250_register_8250_port(&uart);
        if (rc >= 0) ++found;
    }
    return found ? 0 : rc;
}

static void serial8250_remove(struct platform_device *pdev)
{
    for (int i = 0; i < UART_NR; ++i)
        if (serial8250_ports[i].port.dev == &pdev->dev) serial8250_unregister_port(i);
}

static struct platform_driver serial8250_isa_driver = {
    .driver = { .name = "serial8250" }, .probe = serial8250_probe, .remove = serial8250_remove,
};

static int __init serial8250_init(void)
{
    static const struct plat_serial8250_port legacy[] = { SERIAL_PORT_DFNS, {} };
    int rc = uart_register_driver(&serial8250_reg);
    if (rc) return rc;
    rc = platform_driver_register(&serial8250_isa_driver);
    if (rc) goto fail;
    struct platform_device *pdev = platform_device_register_data(NULL, "serial8250",
                                         PLATFORM_DEVID_NONE, legacy, sizeof(legacy));
    if (!IS_ERR(pdev)) return 0;
    rc = PTR_ERR(pdev);
    platform_driver_unregister(&serial8250_isa_driver);
fail:
    uart_unregister_driver(&serial8250_reg);
    return rc;
}
device_initcall(serial8250_init);
