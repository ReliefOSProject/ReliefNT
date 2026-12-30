/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/i8042.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/serio.h>
#include <asm/processor.h>
#include "i8042.h"

#define I8042_DATA_REG 0x60
#define I8042_COMMAND_REG 0x64
#define I8042_STATUS_REG 0x64
#define I8042_KBD_IRQ 1
#define I8042_AUX_IRQ 12
#define I8042_BUFFER_SIZE 128

static DEFINE_SPINLOCK(i8042_lock);
struct i8042_port {
    struct serio *serio;
    unsigned int irq;
};
static struct i8042_port kbd = { .irq = I8042_KBD_IRQ };
static struct i8042_port aux = { .irq = I8042_AUX_IRQ };

static int i8042_wait(u8 mask, u8 expected)
{
    for (unsigned int i = 0; i < 100000; ++i) {
        if ((inb(I8042_STATUS_REG) & mask) == expected)
            return 0;
        cpu_relax();
    }
    return -ETIMEDOUT;
}

static int __i8042_command(u8 *param, int command)
{
    unsigned int send = (command >> 12) & 15, recv = (command >> 8) & 15;
    if ((send || recv) && !param)
        return -EINVAL;
    if (i8042_wait(I8042_STR_IBF, 0))
        return -ETIMEDOUT;
    outb((u8)command, I8042_COMMAND_REG);
    for (unsigned int i = 0; i < send; ++i) {
        if (i8042_wait(I8042_STR_IBF, 0))
            return -ETIMEDOUT;
        outb(param[i], I8042_DATA_REG);
    }
    for (unsigned int i = 0; i < recv; ++i) {
        if (i8042_wait(I8042_STR_OBF, I8042_STR_OBF))
            return -ETIMEDOUT;
        param[i] = inb(I8042_DATA_REG);
    }
    return 0;
}

int i8042_command(u8 *param, int command)
{
    unsigned long flags;
    spin_lock_irqsave(&i8042_lock, flags);
    int ret = __i8042_command(param, command);
    spin_unlock_irqrestore(&i8042_lock, flags);
    return ret;
}
EXPORT_SYMBOL(i8042_command);

static int i8042_write(struct serio *port, u8 data)
{
    if (port->port_data == &aux)
        return i8042_command(&data, I8042_CMD_AUX_SEND);
    unsigned long flags;
    spin_lock_irqsave(&i8042_lock, flags);
    int ret = (inb(I8042_STATUS_REG) & I8042_STR_IBF) ? -EAGAIN : 0;
    if (!ret)
        outb(data, I8042_DATA_REG);
    spin_unlock_irqrestore(&i8042_lock, flags);
    return ret;
}

/* A latched IRQ can outlive its byte. Route the byte by the status sampled
 * with the data, including keyboard traffic interleaved with AUX commands. */
static bool i8042_handle_data(void)
{
    unsigned long flags;
    spin_lock_irqsave(&i8042_lock, flags);
    u8 status = inb(I8042_STATUS_REG);
    if (!(status & I8042_STR_OBF) || status == 0xff) {
        spin_unlock_irqrestore(&i8042_lock, flags);
        return false;
    }
    struct i8042_port *port = (status & I8042_STR_AUXDATA) ? &aux : &kbd;
    u8 data = inb(I8042_DATA_REG);
    spin_unlock_irqrestore(&i8042_lock, flags);
    unsigned int errors = (status & I8042_STR_PARITY ? SERIO_PARITY : 0) |
                          (status & I8042_STR_TIMEOUT ? SERIO_TIMEOUT : 0);
    if (port->serio)
        serio_interrupt(port->serio, data, errors);
    return true;
}

void i8042_poll(struct serio *port)
{
    if (port == aux.serio || port == kbd.serio)
        i8042_handle_data();
}

static irqreturn_t i8042_interrupt(int irq, void *cookie)
{
    (void)irq;
    (void)cookie;
    unsigned int drained = 0;
    while (drained < I8042_BUFFER_SIZE && i8042_handle_data())
        ++drained;
    return IRQ_RETVAL(drained);
}

static int i8042_open(struct serio *port)
{
    if (port->port_data != &aux)
        return 0;
    for (unsigned int i = 0; i < I8042_BUFFER_SIZE && i8042_handle_data(); ++i)
        ;
    unsigned long flags;
    spin_lock_irqsave(&i8042_lock, flags);
    u8 ctr;
    int ret = __i8042_command(NULL, I8042_CMD_AUX_ENABLE);
    if (!ret)
        ret = __i8042_command(&ctr, I8042_CMD_CTL_RCTR);
    if (!ret) {
        ctr = (ctr | I8042_CTR_AUXINT) & ~I8042_CTR_AUXDIS;
        ret = __i8042_command(&ctr, I8042_CMD_CTL_WCTR);
    }
    spin_unlock_irqrestore(&i8042_lock, flags);
    return ret;
}

static void i8042_close(struct serio *port)
{
    if (port->port_data == &aux)
        i8042_command(NULL, I8042_CMD_AUX_DISABLE);
}

static int i8042_start(struct serio *port)
{
    struct i8042_port *p = port->port_data;
    int ret = request_irq(p->irq, i8042_interrupt, 0, "i8042", p);
    if (!ret)
        p->serio = port;
    return ret;
}

static void i8042_stop(struct serio *port)
{
    struct i8042_port *p = port->port_data;
    free_irq(p->irq, p);
    p->serio = NULL;
    synchronize_irq(p == &kbd ? aux.irq : kbd.irq);
}

static int i8042_init(void)
{
    struct serio *keyboard = kzalloc(sizeof(*keyboard), GFP_KERNEL);
    struct serio *mouse = kzalloc(sizeof(*mouse), GFP_KERNEL);
    if (!keyboard || !mouse) {
        kfree(keyboard);
        kfree(mouse);
        return -ENOMEM;
    }
    if (!request_region(I8042_DATA_REG, 1, "i8042"))
        goto busy;
    if (!request_region(I8042_COMMAND_REG, 1, "i8042")) {
        release_region(I8042_DATA_REG, 1);
        goto busy;
    }
    *keyboard = (struct serio){
        .name = "i8042 KBD port", .phys = "isa0060/serio0", .id.type = SERIO_8042_XL,
        .port_data = &kbd, .write = i8042_write, .open = i8042_open, .close = i8042_close,
        .start = i8042_start, .stop = i8042_stop,
    };
    *mouse = (struct serio){
        .name = "i8042 AUX port", .phys = "isa0060/serio1", .id.type = SERIO_8042,
        .port_data = &aux, .write = i8042_write, .open = i8042_open, .close = i8042_close,
        .start = i8042_start, .stop = i8042_stop,
    };
    serio_register_port(keyboard);
    serio_register_port(mouse);
    if (kbd.serio || aux.serio)
        return 0;
    release_region(I8042_COMMAND_REG, 1);
    release_region(I8042_DATA_REG, 1);
    return -ENODEV;
busy:
    kfree(keyboard);
    kfree(mouse);
    return -EBUSY;
}
subsys_initcall(i8042_init);
