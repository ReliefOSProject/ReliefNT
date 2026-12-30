/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SERIAL_BASE_H
#define SERIAL_BASE_H
#include <linux/serial_core.h>
#include <linux/idr.h>

struct serial_ctrl_device {
    struct device dev;
    struct ida port_ida;
};
struct serial_port_device {
    struct device dev;
    struct uart_port *port;
};

struct serial_ctrl_device *serial_base_ctrl_add(struct uart_port *port, unsigned int ctrl_id);
struct serial_port_device *serial_base_port_add(struct uart_port *port, struct serial_ctrl_device *ctrl);
void serial_base_port_device_remove(struct serial_port_device *port_dev);
void serial_base_ctrl_device_remove(struct serial_ctrl_device *ctrl);
int serial_base_driver_register(struct device_driver *driver);
int serial_core_register_port(struct uart_driver *drv, struct uart_port *port);
void serial_core_unregister_port(struct uart_driver *drv, struct uart_port *port);
#endif
