/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SCHED_SIGNAL_H
#define RELIEFNT_LINUX_SCHED_SIGNAL_H
#include <linux/sched.h>
#include <linux/pid.h>

struct tty_struct;

/** @brief Signal and terminal state shared by a thread group. */
struct signal_struct {
    refcount_t sigcnt;
    struct pid *pids[PIDTYPE_MAX];
    struct pid *tty_old_pgrp;
    struct tty_struct *tty;
};

static inline struct pid *task_pgrp(const struct task_struct *task)
{
    return task && task->signal ? task->signal->pids[PIDTYPE_PGID] : NULL;
}
static inline struct pid *task_session(const struct task_struct *task)
{
    return task && task->signal ? task->signal->pids[PIDTYPE_SID] : NULL;
}
void put_signal_struct(struct signal_struct *sig);
struct signal_struct *copy_signal(struct task_struct *parent, bool thread);
void session_clear_tty(struct tty_struct *tty);
void tty_exit_session(struct task_struct *task);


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
