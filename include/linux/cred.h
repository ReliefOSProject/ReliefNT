/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_CRED_H
#define RELIEFNT_LINUX_CRED_H
#include <linux/cred_types.h>
#include <linux/sched.h>
#include <reliefnt/user_namespace.h>

/* Borrowed credentials are valid inside the current execution transaction.
 * Use get_cred() before retaining them beyond it, including across a sleep. */
static inline const struct cred *__task_cred(const struct task_struct *task)
{
    return &task->cred_view;
}
static inline const struct cred *current_cred(void) { return __task_cred(sched_current_task()); }
static inline const struct cred *current_real_cred(void) { return current_cred(); }
const struct cred *get_cred(const struct cred *cred);
const struct cred *get_task_cred(struct task_struct *task);
static inline const struct cred *get_current_cred(void) { return get_cred(current_cred()); }
void put_cred(const struct cred *cred);
struct cred *prepare_creds(void);
int commit_creds(struct cred *new_cred);
void abort_creds(struct cred *new_cred);
void set_groups(struct cred *new_cred, struct group_info *groups);
int set_current_groups(struct group_info *groups);
static inline kuid_t task_uid(const struct task_struct *task) { return __task_cred(task)->uid; }
static inline kuid_t task_euid(const struct task_struct *task) { return __task_cred(task)->euid; }
static inline kuid_t current_uid(void) { return current_cred()->uid; }
static inline kgid_t current_gid(void) { return current_cred()->gid; }
static inline kuid_t current_euid(void) { return current_cred()->euid; }
static inline kgid_t current_egid(void) { return current_cred()->egid; }
static inline kuid_t current_fsuid(void) { return current_cred()->fsuid; }
static inline kgid_t current_fsgid(void) { return current_cred()->fsgid; }
static inline struct user_namespace *current_user_ns(void) { return current_cred()->user_ns; }
static inline struct group_info *get_current_groups(void)
{
    return get_group_info(current_cred()->group_info);
}
int in_group_p(kgid_t gid);
int in_egroup_p(kgid_t gid);
static inline bool cred_capable(const struct cred *cred, const struct user_namespace *ns, int cap)
{
    return cred && user_namespace_capable(cred->user_ns, __kuid_val(cred->euid),
                                           cred->cap_effective.val, ns, cap);
}
#endif
