/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SCHED_H
#define RELIEFNT_LINUX_SCHED_H
#include <uapi/linux/sched.h>
#include <reliefnt/sched.h>
#define MAX_SCHEDULE_TIMEOUT __LONG_MAX__
#define TASK_INTERRUPTIBLE   0x00000001
#define TASK_UNINTERRUPTIBLE 0x00000002
#define TASK_WAKEKILL        0x00000100
#define TASK_KILLABLE        (TASK_UNINTERRUPTIBLE | TASK_WAKEKILL)
#define TASK_NORMAL          (TASK_INTERRUPTIBLE | TASK_UNINTERRUPTIBLE)

/* Drivers and the native scheduler operate on the very same task record.
 * Keep the kernel-only tag spelling local to the Linux interface. */
#define task_struct task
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
