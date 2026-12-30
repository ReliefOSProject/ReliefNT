/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SERIO_H
#define RELIEFNT_LINUX_SERIO_H
#include <linux/device.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/uuid.h>
#include <uapi/linux/serio.h>
#include <linux/bits.h>
#ifndef __KERNEL__
typedef unsigned long kernel_ulong_t;
#endif
#include <linux/mod_devicetable.h>

struct serio {
    void *port_data;
    char name[32], phys[32], firmware_id[128];
    bool manual_bind;
    struct serio_device_id id;
    spinlock_t lock;
    int (*write)(struct serio *, unsigned char);
    int (*open)(struct serio *);
    void (*close)(struct serio *);
    int (*start)(struct serio *);
    void (*stop)(struct serio *);
    struct serio *parent;
    unsigned int depth;
    struct serio_driver *drv;
    struct device dev;
    unsigned int port_no;
    char devname[24];
};

struct serio_driver {
    const char *description;
    const struct serio_device_id *id_table;
    bool manual_bind;
    void (*write_wakeup)(struct serio *);
    irqreturn_t (*interrupt)(struct serio *, unsigned char, unsigned int);
    int (*connect)(struct serio *, struct serio_driver *);
    int (*reconnect)(struct serio *);
    int (*fast_reconnect)(struct serio *);
    void (*disconnect)(struct serio *);
    void (*cleanup)(struct serio *);
    struct device_driver driver;
};

extern const struct bus_type serio_bus;
#define to_serio_port(d) container_of(d, struct serio, dev)
#define to_serio_driver(d) container_of_const(d, struct serio_driver, driver)
int serio_open(struct serio *serio, struct serio_driver *drv);
void serio_close(struct serio *serio);
irqreturn_t serio_interrupt(struct serio *serio, unsigned char data, unsigned int flags);
void __serio_register_port(struct serio *serio, struct module *owner);
#define serio_register_port(serio) __serio_register_port(serio, THIS_MODULE)
void serio_unregister_port(struct serio *serio);
int __serio_register_driver(struct serio_driver *drv, struct module *owner, const char *name);
#define serio_register_driver(drv) __serio_register_driver(drv, THIS_MODULE, KBUILD_MODNAME)
void serio_unregister_driver(struct serio_driver *drv);
#define module_serio_driver(drv) module_driver(drv, serio_register_driver, serio_unregister_driver)
static inline int serio_write(struct serio *serio, unsigned char data)
{
    return serio->write ? serio->write(serio, data) : -1;
}
static inline void *serio_get_drvdata(struct serio *serio)
{
    return dev_get_drvdata(&serio->dev);
}
static inline void serio_set_drvdata(struct serio *serio, void *data)
{
    dev_set_drvdata(&serio->dev, data);
}
#endif
