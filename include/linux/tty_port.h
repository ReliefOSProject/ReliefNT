/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_TTY_PORT_H
#define _LINUX_TTY_PORT_H
#include <linux/bitops.h>
#include <linux/kfifo.h>
#include <linux/tty_driver.h>
#include <linux/tty_buffer.h>

struct tty_port_operations {
    bool (*carrier_raised)(struct tty_port *port);
    void (*dtr_rts)(struct tty_port *port, bool active);
    void (*shutdown)(struct tty_port *port);
    int (*activate)(struct tty_port *port, struct tty_struct *tty);
    void (*destruct)(struct tty_port *port);
};
struct tty_port_client_operations {
    size_t (*receive_buf)(struct tty_port *, const u8 *, const u8 *, size_t);
    void (*lookahead_buf)(struct tty_port *, const u8 *, const u8 *, size_t);
    void (*write_wakeup)(struct tty_port *);
};
struct tty_port {
    struct tty_bufhead buf;
    struct tty_struct *tty, *itty;
    const struct tty_port_operations *ops;
    const struct tty_port_client_operations *client_ops;
    spinlock_t lock;
    int blocked_open, count;
    wait_queue_head_t open_wait, delta_msr_wait;
    unsigned long flags, iflags;
    unsigned char console:1;
    struct mutex mutex, buf_mutex;
    u8 *xmit_buf;
    DECLARE_KFIFO_PTR(xmit_fifo, u8);
    unsigned int close_delay, closing_wait;
    int drain_delay;
    struct kref kref;
    void *client_data;
};
#define TTY_PORT_INITIALIZED 0
#define TTY_PORT_SUSPENDED 1
#define TTY_PORT_ACTIVE 2
#define TTY_PORT_CTS_FLOW 3
#define TTY_PORT_CHECK_CD 4

static inline bool tty_port_initialized(const struct tty_port *port)
{
    return test_bit(TTY_PORT_INITIALIZED, &port->iflags);
}
static inline struct tty_port *tty_port_get(struct tty_port *port)
{
    return port && kref_get_unless_zero(&port->kref) ? port : NULL;
}
void tty_port_init(struct tty_port *port);
void tty_port_destroy(struct tty_port *port);
void tty_port_put(struct tty_port *port);
int tty_port_alloc_xmit_buf(struct tty_port *port);
void tty_port_free_xmit_buf(struct tty_port *port);
void tty_port_link_device(struct tty_port *port, struct tty_driver *driver, unsigned int index);
struct device *tty_port_register_device(struct tty_port *port, struct tty_driver *driver,
                                        unsigned int index, struct device *parent);
struct device *tty_port_register_device_attr(struct tty_port *port, struct tty_driver *driver,
                  unsigned int index, struct device *parent, void *drvdata,
                  const struct attribute_group **groups);
struct tty_struct *tty_port_tty_get(struct tty_port *port);
void tty_port_tty_set(struct tty_port *port, struct tty_struct *tty);
void tty_port_tty_wakeup(struct tty_port *port);
void tty_port_tty_hangup(struct tty_port *port, bool check_clocal);
int tty_port_open(struct tty_port *port, struct tty_struct *tty, struct file *filp);
void tty_port_close(struct tty_port *port, struct tty_struct *tty, struct file *filp);
void tty_port_hangup(struct tty_port *port);
#endif
