/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_CRED_H
#define RELIEFNT_CRED_H
#include <reliefnt/sched.h>

/** @brief Publish a complete identity under exclusive task execution ownership.
 * The caller supplies references for any replaced namespace or group list and
 * releases the old ones afterwards. Scalar-only edits reuse the live pins.
 */
static inline void task_credentials_publish(struct task_struct *task, const struct cred *next)
{
    uint32_t uid = __kuid_val(next->uid);
    if (task->uid != uid)
        task->nproc_exceeded = uid && sched_user_task_count(uid) > sched_task_limits(task)->nproc.rlim_cur;
    task_credentials_prepare(task, __kuid_val(next->euid), __kgid_val(next->egid),
                             __kuid_val(next->fsuid), __kgid_val(next->fsgid),
                             next->cap_permitted.val);
    struct cred live = *next;
    refcount_set(&live.usage, 0);
    task->cred_view = live;
}
#endif
