/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include "tty.h"

struct tty_struct *tty_port_tty_get(struct tty_port *port)
{
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    struct tty_struct *tty = tty_kref_get(port->tty);
    spin_unlock_irqrestore(&port->lock, flags);
    return tty;
}
EXPORT_SYMBOL(tty_port_tty_get);

void tty_port_tty_set(struct tty_port *port, struct tty_struct *tty)
{
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    struct tty_struct *old = port->tty;
    port->tty = tty_kref_get(tty);
    spin_unlock_irqrestore(&port->lock, flags);
    tty_kref_put(old);
}
EXPORT_SYMBOL(tty_port_tty_set);

static size_t tty_port_default_receive_buf(struct tty_port *port, const u8 *cp,
                                           const u8 *fp, size_t count)
{
    struct tty_struct *tty = tty_port_tty_get(port);
    if (!tty) return 0;
    size_t n = n_tty_receive_buf2(tty, cp, fp, count);
    tty_kref_put(tty);
    return n;
}

void tty_port_tty_wakeup(struct tty_port *port)
{
    struct tty_struct *tty = tty_port_tty_get(port);
    if (tty) {
        tty_wakeup(tty);
        tty_kref_put(tty);
    }
}
EXPORT_SYMBOL_GPL(tty_port_tty_wakeup);

static const struct tty_port_client_operations default_client_ops = {
    .receive_buf = tty_port_default_receive_buf,
    .write_wakeup = tty_port_tty_wakeup,
};

void tty_port_init(struct tty_port *port)
{
    *port = (struct tty_port){ .client_ops = &default_client_ops,
                               .close_delay = HZ / 2, .closing_wait = 30 * HZ };
    kref_init(&port->kref);
    spin_lock_init(&port->lock);
    mutex_init(&port->mutex);
    mutex_init(&port->buf_mutex);
    init_waitqueue_head(&port->open_wait);
    init_waitqueue_head(&port->delta_msr_wait);
    tty_buffer_init(port);
}
EXPORT_SYMBOL(tty_port_init);

int tty_port_alloc_xmit_buf(struct tty_port *port)
{
    mutex_lock(&port->buf_mutex);
    int rc = 0;
    if (!port->xmit_buf) {
        rc = kfifo_alloc(&port->xmit_fifo, PAGE_SIZE, GFP_KERNEL);
        if (!rc) port->xmit_buf = port->xmit_fifo.kfifo.data;
    }
    mutex_unlock(&port->buf_mutex);
    return rc;
}
EXPORT_SYMBOL(tty_port_alloc_xmit_buf);

void tty_port_free_xmit_buf(struct tty_port *port)
{
    mutex_lock(&port->buf_mutex);
    kfifo_free(&port->xmit_fifo);
    port->xmit_buf = NULL;
    mutex_unlock(&port->buf_mutex);
}
EXPORT_SYMBOL(tty_port_free_xmit_buf);

void tty_port_destroy(struct tty_port *port)
{
    tty_buffer_free_all(port);
    tty_port_free_xmit_buf(port);
}
EXPORT_SYMBOL(tty_port_destroy);

static void tty_port_destructor(struct kref *ref)
{
    struct tty_port *port = container_of(ref, struct tty_port, kref);
    tty_port_destroy(port);
    if (port->ops && port->ops->destruct) port->ops->destruct(port);
    else kfree(port);
}

void tty_port_put(struct tty_port *port)
{
    if (port) kref_put(&port->kref, tty_port_destructor);
}
EXPORT_SYMBOL(tty_port_put);

void tty_port_link_device(struct tty_port *port, struct tty_driver *driver, unsigned int index)
{
    if (index < driver->num) driver->ports[index] = port;
}
EXPORT_SYMBOL_GPL(tty_port_link_device);

struct device *tty_port_register_device_attr(struct tty_port *port, struct tty_driver *driver,
                  unsigned int index, struct device *parent, void *drvdata,
                  const struct attribute_group **groups)
{
    if (index >= driver->num) return ERR_PTR(-EINVAL);
    tty_port_link_device(port, driver, index);
    struct device *dev = tty_register_device_attr(driver, index, parent, drvdata, groups);
    if (IS_ERR(dev)) driver->ports[index] = NULL;
    return dev;
}
EXPORT_SYMBOL_GPL(tty_port_register_device_attr);

struct device *tty_port_register_device(struct tty_port *port, struct tty_driver *driver,
                                        unsigned int index, struct device *parent)
{
    return tty_port_register_device_attr(port, driver, index, parent, NULL, NULL);
}
EXPORT_SYMBOL_GPL(tty_port_register_device);

int tty_port_open(struct tty_port *port, struct tty_struct *tty, struct file *filp)
{
    (void)filp;
    mutex_lock(&port->mutex);
    int rc = 0;
    if (!tty_port_initialized(port)) {
        tty_port_tty_set(port, tty);
        if (port->ops && port->ops->activate) rc = port->ops->activate(port, tty);
        if (rc) tty_port_tty_set(port, NULL);
        else {
            set_bit(TTY_PORT_INITIALIZED, &port->iflags);
            set_bit(TTY_PORT_ACTIVE, &port->iflags);
            clear_bit(TTY_IO_ERROR, &tty->flags);
        }
    }
    if (!rc) ++port->count;
    mutex_unlock(&port->mutex);
    return rc;
}
EXPORT_SYMBOL(tty_port_open);

static void tty_port_shutdown(struct tty_port *port)
{
    if (test_and_clear_bit(TTY_PORT_INITIALIZED, &port->iflags) &&
        port->ops && port->ops->shutdown) port->ops->shutdown(port);
    clear_bit(TTY_PORT_ACTIVE, &port->iflags);
    tty_port_tty_set(port, NULL);
    tty_buffer_flush(port);
    wake_up_interruptible_all(&port->open_wait);
    wake_up_interruptible_all(&port->delta_msr_wait);
}

void tty_port_close(struct tty_port *port, struct tty_struct *tty, struct file *filp)
{
    (void)filp;
    mutex_lock(&port->mutex);
    if (port->count && !--port->count) {
        if (port->closing_wait && !test_bit(TTY_HUPPED, &tty->flags))
            tty_wait_until_sent(tty, port->closing_wait);
        tty_port_shutdown(port);
    }
    mutex_unlock(&port->mutex);
}
EXPORT_SYMBOL(tty_port_close);

void tty_port_hangup(struct tty_port *port)
{
    mutex_lock(&port->mutex);
    port->count = 0;
    if (port->tty) set_bit(TTY_IO_ERROR, &port->tty->flags);
    tty_port_shutdown(port);
    mutex_unlock(&port->mutex);
}
EXPORT_SYMBOL(tty_port_hangup);

void tty_port_tty_hangup(struct tty_port *port, bool check_clocal)
{
    struct tty_struct *tty = tty_port_tty_get(port);
    if (tty && (!check_clocal || !C_CLOCAL(tty))) tty_hangup(tty);
    tty_kref_put(tty);
}
EXPORT_SYMBOL_GPL(tty_port_tty_hangup);
