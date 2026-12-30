/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_BH_H
#define __LINUX_BH_H
#include <linux/preempt.h>

/** @brief Defer softirq execution on this CPU while leaving hardware IRQs available. */
static inline void local_bh_disable(void)
{
    preempt_count_add(SOFTIRQ_DISABLE_OFFSET);
    __asm__ volatile("" ::: "memory");
}
/// Restore local bottom halves and process pending work at the outermost level.
void local_bh_enable(void);
#endif
