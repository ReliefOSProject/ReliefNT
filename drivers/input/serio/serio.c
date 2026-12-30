/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include <linux/serio.h>
#include <linux/errno.h>
#include <linux/idr.h>
#include <reliefnt/text_stream.h>

static DEFINE_IDR(ports);
static bool ready;

static int serio_match(struct device *dev, const struct device_driver *driver)
{
    struct serio *port = to_serio_port(dev);
    const struct serio_driver *drv = to_serio_driver(driver);
    if (port->manual_bind || drv->manual_bind || !drv->id_table)
        return 0;
    for (const struct serio_device_id *id = drv->id_table; id->type || id->proto; ++id) {
        if ((id->type == SERIO_ANY || id->type == port->id.type) &&
            (id->proto == SERIO_ANY || id->proto == port->id.proto) &&
            (id->id == SERIO_ANY || id->id == port->id.id) &&
            (id->extra == SERIO_ANY || id->extra == port->id.extra))
            return 1;
    }
    return 0;
}

static int serio_probe(struct device *dev)
{
    struct serio_driver *drv = to_serio_driver(dev->driver);
    return drv->connect(to_serio_port(dev), drv);
}

static void serio_remove(struct device *dev)
{
    struct serio_driver *drv = to_serio_driver(dev->driver);
    struct serio *port = to_serio_port(dev);
    if (drv->disconnect)
        drv->disconnect(port);
    if (port->drv)
        serio_close(port);
}

const struct bus_type serio_bus = {
    .name = "serio", .match = serio_match, .probe = serio_probe, .remove = serio_remove,
};
EXPORT_SYMBOL(serio_bus);

static int init_bus(void)
{
    if (ready)
        return 0;
    int ret = bus_register(&serio_bus);
    if (!ret)
        ready = true;
    return ret;
}

static void port_release(struct device *dev)
{
    kfree(to_serio_port(dev));
}

void __serio_register_port(struct serio *port, struct module *owner)
{
    (void)owner;
    int nr = init_bus();
    if (!nr)
        nr = idr_alloc(&ports, port, 0, 0, GFP_KERNEL);
    if (nr < 0) {
        kfree(port);
        return;
    }
    port->port_no = nr;
    struct text_stream name = { .buffer = port->devname, .capacity = sizeof(port->devname) - 1 };
    text_string(&name, "serio");
    text_unsigned(&name, nr);
    port->devname[name.written] = 0;
    port->dev.init_name = port->devname;
    port->dev.bus = &serio_bus;
    port->dev.release = port_release;
    if (port->parent) {
        port->dev.parent = &port->parent->dev;
        port->depth = port->parent->depth + 1;
    }
    spin_lock_init(&port->lock);
    device_initialize(&port->dev);
    if (port->start && port->start(port))
        goto fail;
    if (!device_add(&port->dev))
        return;
    if (port->stop)
        port->stop(port);
fail:
    idr_remove(&ports, nr);
    put_device(&port->dev);
}
EXPORT_SYMBOL(__serio_register_port);

void serio_unregister_port(struct serio *port)
{
    device_del(&port->dev);
    if (port->stop)
        port->stop(port);
    idr_remove(&ports, port->port_no);
    put_device(&port->dev);
}
EXPORT_SYMBOL(serio_unregister_port);

int __serio_register_driver(struct serio_driver *drv, struct module *owner, const char *name)
{
    if (!drv->connect || !drv->interrupt)
        return -EINVAL;
    unsigned long flags;
    kernel_execution_lock_irqsave(&flags);
    int ret = init_bus();
    if (!ret) {
        drv->driver.owner = owner;
        drv->driver.bus = &serio_bus;
        drv->driver.mod_name = name;
        ret = driver_register(&drv->driver);
    }
    kernel_execution_unlock_irqrestore(flags);
    return ret;
}
EXPORT_SYMBOL(__serio_register_driver);

void serio_unregister_driver(struct serio_driver *drv)
{
    unsigned long flags;
    kernel_execution_lock_irqsave(&flags);
    driver_unregister(&drv->driver);
    kernel_execution_unlock_irqrestore(flags);
}
EXPORT_SYMBOL(serio_unregister_driver);

int serio_open(struct serio *port, struct serio_driver *drv)
{
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    if (port->drv) {
        spin_unlock_irqrestore(&port->lock, flags);
        return -EBUSY;
    }
    port->drv = drv;
    spin_unlock_irqrestore(&port->lock, flags);
    int ret = port->open ? port->open(port) : 0;
    if (ret) {
        spin_lock_irqsave(&port->lock, flags);
        port->drv = NULL;
        spin_unlock_irqrestore(&port->lock, flags);
    }
    return ret;
}
EXPORT_SYMBOL(serio_open);

void serio_close(struct serio *port)
{
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    port->drv = NULL;
    spin_unlock_irqrestore(&port->lock, flags);
    if (port->close)
        port->close(port);
}
EXPORT_SYMBOL(serio_close);

irqreturn_t serio_interrupt(struct serio *port, unsigned char data, unsigned int flags)
{
    unsigned long state;
    spin_lock_irqsave(&port->lock, state);
    irqreturn_t ret = port->drv ? port->drv->interrupt(port, data, flags) : IRQ_NONE;
    spin_unlock_irqrestore(&port->lock, state);
    return ret;
}
EXPORT_SYMBOL(serio_interrupt);
