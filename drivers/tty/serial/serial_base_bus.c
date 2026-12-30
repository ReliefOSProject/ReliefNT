/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/init.h>
#include <linux/string.h>
#include "serial_base.h"

static const struct device_type serial_ctrl_type = { .name = "ctrl" };
static const struct device_type serial_port_type = { .name = "port" };

static int serial_base_match(struct device *dev, const struct device_driver *drv)
{
    return dev->type && !strncmp(drv->name, dev->type->name, strlen(dev->type->name));
}

static const struct bus_type serial_base_bus_type = {
    .name = "serial-base",
    .match = serial_base_match,
};

int serial_base_driver_register(struct device_driver *driver)
{
    driver->bus = &serial_base_bus_type;
    return driver_register(driver);
}

static int __init serial_base_init(void)
{
    return bus_register(&serial_base_bus_type);
}
subsys_initcall(serial_base_init);

static void serial_base_ctrl_release(struct device *dev)
{
    struct serial_ctrl_device *ctrl = container_of(dev, struct serial_ctrl_device, dev);
    ida_destroy(&ctrl->port_ida);
    kfree(ctrl);
}

struct serial_ctrl_device *serial_base_ctrl_add(struct uart_port *port, unsigned int ctrl_id)
{
    struct serial_ctrl_device *ctrl = kzalloc(sizeof(*ctrl), GFP_KERNEL);
    if (!ctrl) return ERR_PTR(-ENOMEM);
    ida_init(&ctrl->port_ida);
    device_initialize(&ctrl->dev);
    ctrl->dev.type = &serial_ctrl_type;
    ctrl->dev.bus = &serial_base_bus_type;
    ctrl->dev.parent = port->dev;
    ctrl->dev.release = serial_base_ctrl_release;
    int rc = dev_set_name(&ctrl->dev, "%s:%u", dev_name(port->dev), ctrl_id);
    if (!rc) rc = device_add(&ctrl->dev);
    if (rc) { put_device(&ctrl->dev); return ERR_PTR(rc); }
    return ctrl;
}

static void serial_base_port_release(struct device *dev)
{
    kfree(container_of(dev, struct serial_port_device, dev));
}

struct serial_port_device *serial_base_port_add(struct uart_port *port,
                                                 struct serial_ctrl_device *ctrl)
{
    struct serial_port_device *line = kzalloc(sizeof(*line), GFP_KERNEL);
    if (!line) return ERR_PTR(-ENOMEM);
    int id = ida_alloc_range(&ctrl->port_ida, port->port_id,
                             port->port_id ? port->port_id : ~0U, GFP_KERNEL);
    if (id < 0) { kfree(line); return ERR_PTR(id); }
    port->port_id = id;
    line->port = port;
    device_initialize(&line->dev);
    line->dev.type = &serial_port_type;
    line->dev.bus = &serial_base_bus_type;
    line->dev.parent = &ctrl->dev;
    line->dev.release = serial_base_port_release;
    int rc = dev_set_name(&line->dev, "%s:%u.%u", dev_name(port->dev), port->ctrl_id, port->port_id);
    if (!rc) rc = device_add(&line->dev);
    if (rc) {
        ida_free(&ctrl->port_ida, id);
        put_device(&line->dev);
        return ERR_PTR(rc);
    }
    return line;
}

void serial_base_port_device_remove(struct serial_port_device *line)
{
    struct serial_ctrl_device *ctrl = container_of(line->dev.parent, struct serial_ctrl_device, dev);
    unsigned int index = line->port->port_id;
    device_del(&line->dev);
    ida_free(&ctrl->port_ida, index);
    put_device(&line->dev);
}

void serial_base_ctrl_device_remove(struct serial_ctrl_device *ctrl)
{
    device_unregister(&ctrl->dev);
}
