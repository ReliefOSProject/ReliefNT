/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DELAY_H
#define RELIEFNT_LINUX_DELAY_H
void usleep_range_state(unsigned long min, unsigned long max, unsigned int state);
#include <linux/sched.h>
static inline void usleep_range(unsigned long min, unsigned long max)
{
    usleep_range_state(min, max, TASK_UNINTERRUPTIBLE);
}
void msleep(unsigned int msecs);
unsigned long msleep_interruptible(unsigned int msecs);
void ndelay(unsigned long nsecs);
void udelay(unsigned long usecs);
static inline void mdelay(unsigned long msecs)
{
    while (msecs--) udelay(1000);
}
#endif
