/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SCHED_H
#define _LINUX_SCHED_H
#include <uapi/linux/sched.h>
#include <uapi/linux/sched/types.h>
#include <linux/sched/prio.h>
#include <reliefnt/sched.h>
#include <linux/spinlock.h>

static inline void task_lock(struct task_struct *task) { spin_lock(&task->alloc_lock); }
static inline void task_unlock(struct task_struct *task) { spin_unlock(&task->alloc_lock); }

#define MAX_SCHEDULE_TIMEOUT __LONG_MAX__
#define TASK_INTERRUPTIBLE   0x00000001
#define TASK_UNINTERRUPTIBLE 0x00000002
#define TASK_WAKEKILL        0x00000100
#define TASK_KILLABLE        (TASK_UNINTERRUPTIBLE | TASK_WAKEKILL)
#define TASK_NORMAL          (TASK_INTERRUPTIBLE | TASK_UNINTERRUPTIBLE)

/** Sleep in a schedulable context. Return remaining ticks or zero on expiration. */
long schedule_timeout_uninterruptible(long timeout);
long schedule_timeout_interruptible(long timeout);
long schedule_timeout_killable(long timeout);
long schedule_timeout_idle(long timeout);

#define TASK_COMM_LEN 16
extern struct task_struct init_task;
static inline int task_nice(const struct task_struct *p) { return PRIO_TO_NICE(p->static_prio); }
int task_prio(const struct task_struct *p);
void set_user_nice(struct task_struct *p, long nice);
#if !defined(__KERNEL__) && defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <sched.h>
#define sched_setscheduler reliefnt_host_sched_setscheduler
#else
struct sched_param { int sched_priority; };
#endif
int sched_setscheduler(struct task_struct *p, int policy, const struct sched_param *param);
int sched_setscheduler_nocheck(struct task_struct *p, int policy, const struct sched_param *param);
int sched_setattr(struct task_struct *p, const struct sched_attr *attr);
int sched_setattr_nocheck(struct task_struct *p, const struct sched_attr *attr);
void sched_set_fifo(struct task_struct *p);
void sched_set_fifo_low(struct task_struct *p);
void sched_set_normal(struct task_struct *p, int nice);
void rt_mutex_setprio(struct task_struct *p, struct task_struct *pi_task);
int wake_up_process(struct task_struct *task);
static inline int task_pid_nr(const struct task_struct *task)
{
    return task ? (int)task->pid : 0;
}
static inline int task_tgid_nr(const struct task_struct *task)
{
    return task ? (int)sched_task_tgid(task) : 0;
}
static inline int task_pid_nr_ns(const struct task_struct *task, struct pid_namespace *ns)
{
    return (int)pid_namespace_task_nr(task, ns);
}
static inline int task_tgid_nr_ns(const struct task_struct *task, struct pid_namespace *ns)
{
    return (int)pid_namespace_tgid_nr(task, ns);
}
static inline int task_ppid_nr_ns(const struct task_struct *task, struct pid_namespace *ns)
{
    return (int)pid_namespace_parent_nr(task, ns);
}
static inline struct pid_namespace *task_active_pid_ns(const struct task_struct *task)
{
    return task ? task->pid_ns : NULL;
}
static inline int task_pid_vnr(const struct task_struct *task)
{
    return task_pid_nr_ns(task, task_active_pid_ns(sched_current_task()));
}
static inline int task_tgid_vnr(const struct task_struct *task)
{
    return task_tgid_nr_ns(task, task_active_pid_ns(sched_current_task()));
}
static inline int task_ppid_nr(const struct task_struct *task)
{
    return task_ppid_nr_ns(task, NULL);
}
static inline bool same_thread_group(const struct task_struct *left, const struct task_struct *right)
{
    return left && right && sched_task_tgid(left) == sched_task_tgid(right);
}
#endif
