/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/sched.h>
#include <linux/export.h>
#include <linux/errno.h>

static int do_sched_setscheduler(struct task_struct *p, int policy, const struct sched_param *param,
                                 const struct task_struct *caller)
{
    if (!param || policy < 0) return -EINVAL;
    struct sched_attr attr = {
        .size = sizeof(attr),
        .sched_policy = policy & ~SCHED_RESET_ON_FORK,
        .sched_flags = policy & SCHED_RESET_ON_FORK ? SCHED_FLAG_RESET_ON_FORK : 0,
        .sched_priority = param->sched_priority,
    };
    return sched_task_policy_set(p, caller, &attr, true);
}

int sched_setscheduler(struct task_struct *p, int policy, const struct sched_param *param)
{
    return do_sched_setscheduler(p, policy, param, sched_current_task());
}
EXPORT_SYMBOL_GPL(sched_setscheduler);

int sched_setscheduler_nocheck(struct task_struct *p, int policy, const struct sched_param *param)
{
    return do_sched_setscheduler(p, policy, param, NULL);
}

int sched_setattr(struct task_struct *p, const struct sched_attr *attr)
{
    return sched_task_policy_set(p, sched_current_task(), attr, false);
}
EXPORT_SYMBOL_GPL(sched_setattr);

int sched_setattr_nocheck(struct task_struct *p, const struct sched_attr *attr)
{
    return sched_task_policy_set(p, NULL, attr, false);
}
EXPORT_SYMBOL_GPL(sched_setattr_nocheck);

void sched_set_fifo(struct task_struct *p)
{
    const struct sched_param param = { .sched_priority = MAX_RT_PRIO / 2 };
    sched_setscheduler_nocheck(p, SCHED_FIFO, &param);
}
EXPORT_SYMBOL_GPL(sched_set_fifo);

void sched_set_fifo_low(struct task_struct *p)
{
    const struct sched_param param = { .sched_priority = 1 };
    sched_setscheduler_nocheck(p, SCHED_FIFO, &param);
}
EXPORT_SYMBOL_GPL(sched_set_fifo_low);

void sched_set_normal(struct task_struct *p, int nice)
{
    const struct sched_attr attr = { .size = sizeof(attr), .sched_policy = SCHED_NORMAL, .sched_nice = nice };
    sched_setattr_nocheck(p, &attr);
}
EXPORT_SYMBOL_GPL(sched_set_normal);
