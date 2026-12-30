/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/init.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include "serial_base.h"

static DEFINE_MUTEX(port_mutex);

/* Multiple ports can share one PCI or platform controller. A controller is
 * removed only after its last tty and port have been unregistered. */
static struct serial_ctrl_device *find_ctrl(struct uart_driver *reg, struct uart_port *port)
{
    for (int i = 0; i < reg->nr; ++i) {
        struct uart_port *other = reg->state[i].uart_port;
        if (!other || other == port || !other->port_dev) continue;
        if (other->dev == port->dev && other->ctrl_id == port->ctrl_id)
            return container_of(other->port_dev->dev.parent, struct serial_ctrl_device, dev);
    }
    return NULL;
}

int uart_add_one_port(struct uart_driver *reg, struct uart_port *port)
{
    if (!reg || !reg->state || !port || !port->ops || !port->dev ||
        port->line >= (unsigned int)reg->nr) return -EINVAL;
    mutex_lock(&port_mutex);
    int rc = -EBUSY;
    if (reg->state[port->line].uart_port) goto out;
    struct serial_ctrl_device *ctrl = find_ctrl(reg, port);
    bool first = !ctrl;
    if (!ctrl) ctrl = serial_base_ctrl_add(port, port->ctrl_id);
    if (IS_ERR(ctrl)) { rc = PTR_ERR(ctrl); goto out; }
    struct serial_port_device *line = serial_base_port_add(port, ctrl);
    if (IS_ERR(line)) {
        rc = PTR_ERR(line);
        goto drop_ctrl;
    }
    port->port_dev = line;
    rc = serial_core_register_port(reg, port);
    if (!rc) goto out;
    serial_base_port_device_remove(line);
    port->port_dev = NULL;
drop_ctrl:
    if (first) serial_base_ctrl_device_remove(ctrl);
out:
    mutex_unlock(&port_mutex);
    return rc;
}
EXPORT_SYMBOL(uart_add_one_port);

void uart_remove_one_port(struct uart_driver *reg, struct uart_port *port)
{
    mutex_lock(&port_mutex);
    if (port->port_dev && port->line < (unsigned int)reg->nr &&
        reg->state[port->line].uart_port == port) {
        struct serial_ctrl_device *ctrl =
            container_of(port->port_dev->dev.parent, struct serial_ctrl_device, dev);
        serial_core_unregister_port(reg, port);
        serial_base_port_device_remove(port->port_dev);
        port->port_dev = NULL;
        if (!find_ctrl(reg, port)) serial_base_ctrl_device_remove(ctrl);
    }
    mutex_unlock(&port_mutex);
}
EXPORT_SYMBOL(uart_remove_one_port);

static int __uart_read_properties(struct uart_port *port, bool use_defaults)
{
    struct device *dev = port->dev;
    u32 shift = use_defaults ? 0 : port->regshift, width = 1, offset = 0;
    device_property_read_u32(dev, "clock-frequency", &port->uartclk);
    device_property_read_u32(dev, "reg-shift", &shift);
    device_property_read_u32(dev, "reg-io-width", &width);
    device_property_read_u32(dev, "reg-offset", &offset);
    if (shift > 28 || offset > port->mapsize) return -EINVAL;
    port->regshift = shift;
    port->mapbase += offset;
    port->mapsize -= offset;
    switch (width) {
    case 1: port->iotype = UPIO_MEM; break;
    case 2: port->iotype = UPIO_MEM16; break;
    case 4:
        port->iotype = device_property_read_bool(dev, "big-endian") ? UPIO_MEM32BE : UPIO_MEM32;
        break;
    default:
        if (!use_defaults) return -EINVAL;
        port->iotype = UPIO_UNKNOWN;
    }
    device_property_read_u32(dev, "fifo-size", &port->fifosize);
    if (device_property_read_bool(dev, "no-loopback-test")) port->flags |= UPF_SKIP_TEST;
    int irq = dev_is_platform(dev) ? platform_get_irq(to_platform_device(dev), 0)
                                   : fwnode_irq_get(dev_fwnode(dev), 0);
    if (irq == -EPROBE_DEFER || (irq < 0 && use_defaults)) return irq;
    port->irq = irq > 0 ? irq : 0;
    port->flags |= UPF_SHARE_IRQ;
    return 0;
}

/** @copydoc uart_read_port_properties */
int uart_read_port_properties(struct uart_port *port)
{
    return __uart_read_properties(port, true);
}
EXPORT_SYMBOL_GPL(uart_read_port_properties);

/** @copydoc uart_read_and_validate_port_properties */
int uart_read_and_validate_port_properties(struct uart_port *port)
{
    return __uart_read_properties(port, false);
}
EXPORT_SYMBOL_GPL(uart_read_and_validate_port_properties);
