/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SCHED_SIGNAL_H
#define RELIEFNT_LINUX_SCHED_SIGNAL_H
#include <linux/sched.h>

/* Internal syscall restart results must never be exported in the user errno ABI. */
#ifndef ERESTARTSYS
#define ERESTARTSYS 512
#endif
static inline int signal_pending(struct task_struct *task)
{
    if (!task) return 0;
    uint64_t pending = __atomic_load_n(&task->pending_signals, __ATOMIC_ACQUIRE) |
                       __atomic_load_n(sched_task_process_pending(task), __ATOMIC_ACQUIRE);
    return !!(pending & ~__atomic_load_n(&task->blocked_signals, __ATOMIC_ACQUIRE));
}
int fatal_signal_pending(struct task_struct *task);
static inline int signal_pending_state(unsigned int state, struct task_struct *task)
{
    if (state & TASK_INTERRUPTIBLE) return signal_pending(task);
    return (state & TASK_WAKEKILL) && fatal_signal_pending(task);
}
#endif
