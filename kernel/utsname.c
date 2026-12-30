/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/nsproxy.h>
#include <linux/proc_ns.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/utsname.h>
#include <linux/user_namespace.h>

DECLARE_RWSEM(uts_sem);

static struct uts_namespace *task_uts_ns(struct task_struct *task)
{
    return task && task->nsproxy && task->nsproxy->uts_ns ? task->nsproxy->uts_ns : &init_uts_ns;
}

/** @copydoc utsname */
struct new_utsname *utsname(void)
{
    return &task_uts_ns(sched_current_task())->name;
}

/** @copydoc copy_utsname */
struct uts_namespace *copy_utsname(unsigned long flags, struct user_namespace *owner,
                                   struct uts_namespace *old)
{
    if (!old) old = &init_uts_ns;
    if (!(flags & CLONE_NEWUTS)) {
        get_uts_ns(old);
        return old;
    }
    struct uts_namespace *ns = kzalloc(sizeof(*ns), GFP_KERNEL);
    if (!ns) return ERR_PTR(-ENOMEM);
    int err = ns_alloc_inum(&ns->ns);
    if (err) {
        kfree(ns);
        return ERR_PTR(err);
    }
    refcount_set(&ns->ns.count, 1);
    ns->ns.ops = &utsns_operations;
    ns->user_ns = get_user_ns(owner);
    down_read(&uts_sem);
    ns->name = old->name;
    up_read(&uts_sem);
    return ns;
}

/** @copydoc free_uts_ns */
void free_uts_ns(struct uts_namespace *ns)
{
    ns_free_inum(&ns->ns);
    put_user_ns(ns->user_ns);
    kfree(ns);
}

static struct ns_common *utsns_get(struct task_struct *task)
{
    task_lock(task);
    struct uts_namespace *ns = task->nsproxy ? task_uts_ns(task) : NULL;
    if (ns) get_uts_ns(ns);
    task_unlock(task);
    return ns ? &ns->ns : NULL;
}

static struct uts_namespace *to_uts_ns(struct ns_common *ns)
{
    return container_of(ns, struct uts_namespace, ns);
}

static void utsns_put(struct ns_common *ns)
{
    put_uts_ns(to_uts_ns(ns));
}

static int utsns_install(struct nsset *set, struct ns_common *common)
{
    struct task_struct *task = sched_current_task();
    struct uts_namespace *ns = to_uts_ns(common);
    if (!task || !task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
        !task_ns_capable(task, ns->user_ns, CAP_SYS_ADMIN))
        return -EPERM;
    get_uts_ns(ns);
    put_uts_ns(set->nsproxy->uts_ns);
    set->nsproxy->uts_ns = ns;
    return 0;
}

static struct user_namespace *utsns_owner(struct ns_common *ns)
{
    return to_uts_ns(ns)->user_ns;
}

const struct proc_ns_operations utsns_operations = {
    .name = "uts", .type = CLONE_NEWUTS, .get = utsns_get, .put = utsns_put,
    .install = utsns_install, .owner = utsns_owner,
};
