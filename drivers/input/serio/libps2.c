/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include <linux/errno.h>
#include <linux/ktime.h>
#include <linux/libps2.h>
#include "i8042.h"

#define PS2_WAIT_ACK  1UL
#define PS2_WAIT_DATA 2UL
#define PS2_WAIT_ID   4UL
#define PS2_ACK       0xfa
#define PS2_RESEND    0xfe

bool ps2_is_keyboard_id(u8 id_byte)
{
    switch (id_byte) {
    case 0xab: case 0xac: case 0x2b: case 0x5d: case 0x60: case 0x47:
        return true;
    default: return false;
    }
}
EXPORT_SYMBOL(ps2_is_keyboard_id);

void ps2_init(struct ps2dev *ps2, struct serio *serio,
              ps2_pre_receive_handler_t pre, ps2_receive_handler_t receive)
{
    *ps2 = (struct ps2dev){ .serio = serio, .pre_receive_handler = pre,
                             .receive_handler = receive };
    mutex_init(&ps2->cmd_mutex);
}
EXPORT_SYMBOL(ps2_init);

void ps2_begin_command(struct ps2dev *ps2)
{
    mutex_lock(&ps2->cmd_mutex);
}
EXPORT_SYMBOL(ps2_begin_command);

void ps2_end_command(struct ps2dev *ps2)
{
    mutex_unlock(&ps2->cmd_mutex);
}
EXPORT_SYMBOL(ps2_end_command);

/* Early binding can run before the scheduler or with interrupts masked.
 * The controller routes polled bytes through the same receive path as IRQs.
 * Bound the loop even if the clock has not started advancing yet. */
static int ps2_wait(struct ps2dev *ps2, unsigned long wait, unsigned int timeout)
{
    ktime_t start = ktime_get();
    for (unsigned int i = 0; i < 100000; ++i) {
        if (!(__atomic_load_n(&ps2->flags, __ATOMIC_ACQUIRE) & wait))
            return 0;
        if (timeout && ktime_us_delta(ktime_get(), start) >= (s64)timeout * 1000)
            break;
        i8042_poll(ps2->serio);
        cpu_relax();
    }
    return -ETIMEDOUT;
}

int ps2_sendbyte(struct ps2dev *ps2, u8 byte, unsigned int timeout)
{
    unsigned long flags;
    spin_lock_irqsave(&ps2->serio->lock, flags);
    ps2->nak = 0;
    unsigned long state = PS2_WAIT_ACK;
    if (byte == 0xf2 && ps2->cmdcnt == 2) state |= PS2_WAIT_ID;
    __atomic_store_n(&ps2->flags, state, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&ps2->serio->lock, flags);
    int ret = serio_write(ps2->serio, byte);
    if (!ret)
        ret = ps2_wait(ps2, PS2_WAIT_ACK, timeout);
    spin_lock_irqsave(&ps2->serio->lock, flags);
    if (ret)
        __atomic_store_n(&ps2->flags, 0, __ATOMIC_RELEASE);
    else if (ps2->nak != PS2_ACK)
        ret = ps2->nak == PS2_RESEND ? -EAGAIN : -EIO;
    spin_unlock_irqrestore(&ps2->serio->lock, flags);
    return ret;
}
EXPORT_SYMBOL(ps2_sendbyte);

int __ps2_command(struct ps2dev *ps2, u8 *param, unsigned int command)
{
    unsigned int send = (command >> 12) & 15, receive = (command >> 8) & 15;
    if (((send || receive) && !param) || receive > sizeof(ps2->cmdbuf))
        return -EINVAL;
    unsigned long flags;
    int ret = 0;
    for (unsigned int i = 0; i <= send; ++i) {
        spin_lock_irqsave(&ps2->serio->lock, flags);
        ps2->cmdcnt = i == send ? receive : 0;
        if (command == 0x02f2) ps2->cmdbuf[0] = 0;
        spin_unlock_irqrestore(&ps2->serio->lock, flags);
        for (int attempt = 0; attempt < 3; ++attempt) {
            ret = ps2_sendbyte(ps2, i ? param[i - 1] : (u8)command, 100);
            if (ret != -EAGAIN)
                break;
        }
        if (ret)
            break;
    }
    if (!ret && receive)
        ret = ps2_wait(ps2, PS2_WAIT_DATA, 500);
    spin_lock_irqsave(&ps2->serio->lock, flags);
    if (!ret && ps2->nak != PS2_ACK)
        ret = -EIO;
    if (!ret)
        for (unsigned int i = 0; i < receive; ++i)
            param[i] = ps2->cmdbuf[receive - i - 1];
    ps2->cmdcnt = 0;
    __atomic_store_n(&ps2->flags, 0, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&ps2->serio->lock, flags);
    return ret;
}
EXPORT_SYMBOL(__ps2_command);

int ps2_command(struct ps2dev *ps2, u8 *param, unsigned int command)
{
    ps2_begin_command(ps2);
    int ret = __ps2_command(ps2, param, command);
    ps2_end_command(ps2);
    return ret;
}
EXPORT_SYMBOL(ps2_command);

irqreturn_t ps2_interrupt(struct serio *port, u8 data, unsigned int flags)
{
    struct ps2dev *ps2 = serio_get_drvdata(port);
    if (!ps2)
        return IRQ_NONE;
    enum ps2_disposition disposition = ps2->pre_receive_handler ?
        ps2->pre_receive_handler(ps2, data, flags) :
        (flags & (SERIO_PARITY | SERIO_TIMEOUT)) ? PS2_ERROR : PS2_PROCESS;
    if (disposition == PS2_IGNORE)
        return IRQ_HANDLED;
    unsigned long state = __atomic_load_n(&ps2->flags, __ATOMIC_RELAXED);
    if (disposition == PS2_ERROR) {
        ps2->nak = 0;
        __atomic_store_n(&ps2->flags, 0, __ATOMIC_RELEASE);
    } else if ((state & PS2_WAIT_ACK) && (data == PS2_ACK || data == PS2_RESEND || data == 0xfc)) {
        ps2->nak = data;
        __atomic_store_n(&ps2->flags, data == PS2_ACK && ps2->cmdcnt ?
                         PS2_WAIT_DATA | (state & PS2_WAIT_ID) : 0,
                         __ATOMIC_RELEASE);
    } else if (state & PS2_WAIT_DATA) {
        ps2->cmdbuf[--ps2->cmdcnt] = data;
        if (!ps2->cmdcnt || ((state & PS2_WAIT_ID) && !ps2_is_keyboard_id(data)))
            __atomic_store_n(&ps2->flags, 0, __ATOMIC_RELEASE);
    } else if (ps2->receive_handler) {
        ps2->receive_handler(ps2, data);
    }
    return IRQ_HANDLED;
}
EXPORT_SYMBOL(ps2_interrupt);
