/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SCHED_RT_H
#define _LINUX_SCHED_RT_H
#include <linux/sched.h>
#include <linux/jiffies.h>

#define RR_TIMESLICE (100 * HZ / 1000)
static inline int rt_prio(int prio) { return (unsigned int)prio < MAX_RT_PRIO; }
static inline int rt_task(const struct task_struct *p) { return rt_prio(p->prio); }
static inline bool rt_policy(int policy) { return policy == SCHED_FIFO || policy == SCHED_RR; }
static inline bool task_is_realtime(const struct task_struct *p)
{
    return rt_policy(p->policy) || p->policy == SCHED_DEADLINE;
}
extern int sched_rr_timeslice;
extern int sysctl_sched_rt_period;
extern int sysctl_sched_rt_runtime;
#endif
