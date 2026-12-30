/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IRQRETURN_H
#define RELIEFNT_LINUX_IRQRETURN_H
enum irqreturn {
    IRQ_NONE = 0,
    IRQ_HANDLED = 1,
    IRQ_WAKE_THREAD = 2,
};
typedef enum irqreturn irqreturn_t;
#define IRQ_RETVAL(x) ((x) ? IRQ_HANDLED : IRQ_NONE)
#endif
