/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <reliefnt/cred.h>

/** @brief Pin an immutable credential or capture the live task view.
 * @return Owned reference or NULL on allocation failure. The caller keeps
 * the source stable under execution ownership until capture has completed.
 */
const struct cred *get_cred(const struct cred *cred)
{
    if (!cred) return NULL;
    if (refcount_read(&cred->usage)) {
        refcount_inc(&((struct cred *)cred)->usage);
        return cred;
    }
    struct cred *copy = kmemdup(cred, sizeof(*copy), GFP_KERNEL_ACCOUNT);
    if (!copy) return NULL;
    refcount_set(&copy->usage, 1);
    copy->user_ns = user_namespace_get(cred->user_ns);
    copy->group_info = get_group_info(cred->group_info);
    return copy;
}
EXPORT_SYMBOL(get_cred);

const struct cred *get_task_cred(struct task_struct *task)
{
    return task ? get_cred(__task_cred(task)) : NULL;
}
EXPORT_SYMBOL(get_task_cred);

/** @brief Release an owned snapshot after the final provider callback. */
void put_cred(const struct cred *cred)
{
    if (!cred || !refcount_dec_and_test(&((struct cred *)cred)->usage)) return;
    put_group_info(cred->group_info);
    user_namespace_put(cred->user_ns);
    kfree(cred);
}
EXPORT_SYMBOL(put_cred);

/** @brief Prepare an unpublished copy, including independent references to shared objects. */
struct cred *prepare_creds(void)
{
    struct task *task = sched_current_task();
    /* The live prefix always has usage zero, so get_cred creates a private copy. */
    return task ? (struct cred *)get_cred(__task_cred(task)) : NULL;
}
EXPORT_SYMBOL(prepare_creds);

void abort_creds(struct cred *new_cred)
{
    put_cred(new_cred);
}
EXPORT_SYMBOL(abort_creds);

/** @brief Consume a prepared credential. Any old file snapshots retain their own pins. */
int commit_creds(struct cred *new_cred)
{
    struct task *task = sched_current_task();
    if (!task || !new_cred || !refcount_read(&new_cred->usage)) return -EINVAL;
    struct group_info *old_groups = task->groups;
    struct user_namespace *old_ns = task->user_ns;
    get_group_info(new_cred->group_info);
    user_namespace_get(new_cred->user_ns);
    task_credentials_publish(task, new_cred);
    put_group_info(old_groups);
    user_namespace_put(old_ns);
    put_cred(new_cred);
    return 0;
}
EXPORT_SYMBOL(commit_creds);

int set_current_groups(struct group_info *groups)
{
    struct cred *new_cred = prepare_creds();
    if (!new_cred) return -ENOMEM;
    set_groups(new_cred, groups);
    return commit_creds(new_cred);
}
EXPORT_SYMBOL(set_current_groups);

kuid_t make_kuid(struct user_namespace *ns, uid_t uid)
{
    return KUIDT_INIT(user_namespace_id_to_kernel(ns, false, uid));
}
EXPORT_SYMBOL(make_kuid);

kgid_t make_kgid(struct user_namespace *ns, gid_t gid)
{
    return KGIDT_INIT(user_namespace_id_to_kernel(ns, true, gid));
}
EXPORT_SYMBOL(make_kgid);

uid_t from_kuid(struct user_namespace *ns, kuid_t uid)
{
    return user_namespace_id_from_kernel(ns, false, __kuid_val(uid));
}
EXPORT_SYMBOL(from_kuid);

gid_t from_kgid(struct user_namespace *ns, kgid_t gid)
{
    return user_namespace_id_from_kernel(ns, true, __kgid_val(gid));
}
EXPORT_SYMBOL(from_kgid);

uid_t from_kuid_munged(struct user_namespace *ns, kuid_t uid)
{
    return user_namespace_id_from_kernel_munged(ns, false, __kuid_val(uid));
}
EXPORT_SYMBOL(from_kuid_munged);

gid_t from_kgid_munged(struct user_namespace *ns, kgid_t gid)
{
    return user_namespace_id_from_kernel_munged(ns, true, __kgid_val(gid));
}
EXPORT_SYMBOL(from_kgid_munged);

int in_group_p(kgid_t gid)
{
    const struct cred *cred = current_cred();
    return gid_eq(cred->fsgid, gid) || groups_search(cred->group_info, gid);
}
EXPORT_SYMBOL(in_group_p);

int in_egroup_p(kgid_t gid)
{
    const struct cred *cred = current_cred();
    return gid_eq(cred->egid, gid) || groups_search(cred->group_info, gid);
}
EXPORT_SYMBOL(in_egroup_p);

bool ns_capable(struct user_namespace *ns, int cap)
{
    struct task *task = sched_current_task();
    return task && cred_capable(__task_cred(task), ns, cap);
}
EXPORT_SYMBOL(ns_capable);

bool capable(int cap) { return ns_capable(NULL, cap); }
EXPORT_SYMBOL(capable);

bool file_ns_capable(const struct file *file, struct user_namespace *ns, int cap)
{
    return file && cred_capable(file->f_cred, ns, cap);
}
EXPORT_SYMBOL(file_ns_capable);
