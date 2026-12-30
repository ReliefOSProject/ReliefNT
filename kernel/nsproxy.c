/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/proc_ns.h>
#include <linux/cred.h>
#include <reliefnt/syscall_internal.h>
#include <linux/err.h>
#include <linux/nsproxy.h>
#include <linux/mnt_namespace.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/utsname.h>
#include <net/net_namespace.h>
#include <linux/cgroup.h>
#include <linux/ipc_namespace.h>
#include <linux/pid_namespace.h>
#include <linux/user_namespace.h>

struct nsproxy init_nsproxy = {
    .count = REFCOUNT_INIT(1),
    .uts_ns = &init_uts_ns,
};

void free_nsproxy(struct nsproxy *ns)
{
    put_mnt_ns(ns->mnt_ns);
    put_uts_ns(ns->uts_ns);
    put_ipc_ns(ns->ipc_ns);
    put_pid_ns(ns->pid_ns_for_children);
    put_net(ns->net_ns);
    put_cgroup_ns(ns->cgroup_ns);
    kfree(ns);
}

/** @copydoc create_new_namespaces */
struct nsproxy *create_new_namespaces(unsigned long flags, struct task_struct *task,
                                      struct user_namespace *user_ns, struct task_fs_paths *paths)
{
    struct nsproxy *old = task->nsproxy;
    struct nsproxy *ns = kzalloc(sizeof(*ns), GFP_KERNEL);
    if (!ns) return ERR_PTR(-ENOMEM);
    refcount_set(&ns->count, 1);

    int err;
    ns->uts_ns = copy_utsname(flags, user_ns, old->uts_ns);
    if (IS_ERR(ns->uts_ns)) {
        err = PTR_ERR(ns->uts_ns);
        ns->uts_ns = NULL;
        goto fail;
    }
    if (flags & CLONE_NEWIPC) {
        err = ipc_namespace_create(user_ns, &ns->ipc_ns);
        if (err) goto fail;
    } else {
        ns->ipc_ns = get_ipc_ns(old->ipc_ns);
    }
    if (flags & CLONE_NEWPID) {
        if (task->pid_ns != old->pid_ns_for_children) { err = -EINVAL; goto fail; }
        err = pid_namespace_create(task->pid_ns, user_ns, &ns->pid_ns_for_children);
        if (err) goto fail;
    } else {
        ns->pid_ns_for_children = get_pid_ns(old->pid_ns_for_children);
    }
    if (flags & CLONE_NEWCGROUP) {
        err = cgroup_namespace_create(task, user_ns, &ns->cgroup_ns);
        if (err) goto fail;
    } else {
        ns->cgroup_ns = old->cgroup_ns;
        get_cgroup_ns(ns->cgroup_ns);
    }
    ns->net_ns = copy_net_ns(flags, user_ns, old->net_ns);
    if (IS_ERR(ns->net_ns)) {
        err = PTR_ERR(ns->net_ns);
        ns->net_ns = NULL;
        goto fail;
    }
    if (flags & CLONE_NEWNS) {
        if (!paths) { err = -EINVAL; goto fail; }
        err = sched_task_fs_snapshot(task, user_ns, paths);
        if (err) goto fail;
        ns->mnt_ns = paths->ns;
    } else {
        ns->mnt_ns = old->mnt_ns;
    }
    get_mnt_ns(ns->mnt_ns);
    return ns;
fail:
    free_nsproxy(ns);
    return ERR_PTR(err);
}

/** @brief A fork without CLONE_NEW* increments only the shared proxy reference. */
int copy_namespaces(unsigned long flags, struct task_struct *task)
{
    if (!(flags & (CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWNET |
                   CLONE_NEWPID | CLONE_NEWCGROUP))) {
        get_nsproxy(task->nsproxy);
        return 0;
    }
    struct task_struct *parent = sched_current_task();
    if (!task_ns_capable(parent, task->user_ns, CAP_SYS_ADMIN)) return -EPERM;
    if ((flags & CLONE_NEWIPC) && (flags & CLONE_SYSVSEM)) return -EINVAL;
    struct nsproxy *new = create_new_namespaces(flags, parent, task->user_ns, &task->fs_paths);
    if (IS_ERR(new)) return PTR_ERR(new);
    task->nsproxy = new;
    return 0;
}

/** @brief Publish the whole replacement under task_lock and retire outside it. */
void switch_task_namespaces(struct task_struct *task, struct nsproxy *new)
{
    task_lock(task);
    struct nsproxy *old = task->nsproxy;
    task->nsproxy = new;
    task_unlock(task);
    put_nsproxy(old);
}

void exit_task_namespaces(struct task_struct *task)
{
    switch_task_namespaces(task, NULL);
}

struct pid_namespace init_pid_ns = {
    .ns = { .count = REFCOUNT_INIT(2), .inum = PROC_PID_INIT_INO, .ops = &pidns_operations },
    .user_ns = &init_user_ns, .child_reaper_pid = 1,
};
struct ipc_namespace init_ipc_ns = {
    .ns = { .count = REFCOUNT_INIT(1), .inum = PROC_IPC_INIT_INO, .ops = &ipcns_operations },
    .user_ns = &init_user_ns,
};
struct cgroup_namespace init_cgroup_ns = {
    .ns = { .count = REFCOUNT_INIT(1), .inum = PROC_CGROUP_INIT_INO, .ops = &cgroupns_operations },
    .user_ns = &init_user_ns,
};

static struct user_namespace *userns_owner(struct ns_common *ns)
{
    struct user_namespace *user_ns = container_of(ns, struct user_namespace, ns);
    if (user_ns == &init_user_ns) return NULL;
    return user_ns->parent ? user_ns->parent : &init_user_ns;
}

struct ns_common *ns_get_owner(struct ns_common *ns)
{
    struct user_namespace *viewer = current_user_ns();
    struct user_namespace *owner = ns->ops->owner(ns);
    if (!owner && ns->ops == &userns_operations) return ERR_PTR(-EPERM);
    if (!owner) owner = &init_user_ns;
    if (!viewer) viewer = &init_user_ns;
    for (struct user_namespace *p = owner; p; p = userns_owner(&p->ns))
        if (viewer == p) return &get_user_ns(owner)->ns;
    return ERR_PTR(-EPERM);
}

static struct ns_common *userns_get(struct task_struct *task)
{
    task_lock(task);
    struct user_namespace *ns = get_user_ns(task->user_ns ? task->user_ns : &init_user_ns);
    task_unlock(task);
    return &ns->ns;
}

static void userns_put(struct ns_common *ns)
{
    put_user_ns(container_of(ns, struct user_namespace, ns));
}

static int userns_install(struct nsset *set, struct ns_common *ns)
{
    struct user_namespace *user_ns = container_of(ns, struct user_namespace, ns);
    (void)set;
    return sched_task_user_namespace_join(sched_current_task(),
                                         user_ns == &init_user_ns ? NULL : user_ns);
}

const struct proc_ns_operations userns_operations = {
    .name = "user", .type = CLONE_NEWUSER, .get = userns_get, .put = userns_put,
    .install = userns_install, .owner = userns_owner, .get_parent = ns_get_owner,
};

static struct ns_common *pidns_get(struct task_struct *task)
{
    task_lock(task);
    struct pid_namespace *ns = get_pid_ns(task->pid_ns ? task->pid_ns : &init_pid_ns);
    task_unlock(task);
    return &ns->ns;
}

static struct ns_common *pidns_for_children_get(struct task_struct *task)
{
    struct pid_namespace *pid = NULL;
    task_lock(task);
    if (task->nsproxy) {
        pid = task->nsproxy->pid_ns_for_children;
        if (!pid) pid = &init_pid_ns;
        if (pid->child_reaper_pid) get_pid_ns(pid);
        else pid = NULL;
    }
    task_unlock(task);
    return pid ? &pid->ns : NULL;
}

static void pidns_put(struct ns_common *ns)
{
    put_pid_ns(container_of(ns, struct pid_namespace, ns));
}

static struct user_namespace *pidns_owner(struct ns_common *ns)
{
    return container_of(ns, struct pid_namespace, ns)->user_ns;
}

static struct ns_common *pidns_get_parent(struct ns_common *ns)
{
    struct pid_namespace *pid = container_of(ns, struct pid_namespace, ns);
    struct task_struct *task = sched_current_task();
    if (pid == &init_pid_ns || !pid_namespace_is_descendant(pid->parent, task->pid_ns))
        return ERR_PTR(-EPERM);
    return &get_pid_ns(pid->parent ? pid->parent : &init_pid_ns)->ns;
}

static bool can_install_ns(struct user_namespace *owner)
{
    struct task_struct *task = sched_current_task();
    if (owner == &init_user_ns) owner = NULL;
    return task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) &&
           task_ns_capable(task, owner, CAP_SYS_ADMIN);
}

static int pidns_install(struct nsset *set, struct ns_common *ns)
{
    struct pid_namespace *pid = container_of(ns, struct pid_namespace, ns);
    if (!can_install_ns(pid->user_ns)) return -EPERM;
    if (pid == &init_pid_ns) pid = NULL;
    if (!pid_namespace_is_descendant(pid, sched_current_task()->pid_ns)) return -EINVAL;
    put_pid_ns(set->nsproxy->pid_ns_for_children);
    set->nsproxy->pid_ns_for_children = get_pid_ns(pid);
    return 0;
}

const struct proc_ns_operations pidns_operations = {
    .name = "pid", .type = CLONE_NEWPID, .get = pidns_get, .put = pidns_put,
    .install = pidns_install, .owner = pidns_owner, .get_parent = pidns_get_parent,
};
const struct proc_ns_operations pidns_for_children_operations = {
    .name = "pid_for_children", .real_ns_name = "pid", .type = CLONE_NEWPID,
    .get = pidns_for_children_get, .put = pidns_put, .install = pidns_install,
    .owner = pidns_owner, .get_parent = pidns_get_parent,
};

static struct ns_common *ipcns_get(struct task_struct *task)
{
    struct ipc_namespace *ns = NULL;
    task_lock(task);
    if (task->nsproxy)
        ns = get_ipc_ns(task->nsproxy->ipc_ns ? task->nsproxy->ipc_ns : &init_ipc_ns);
    task_unlock(task);
    return ns ? &ns->ns : NULL;
}

static void ipcns_put(struct ns_common *ns)
{
    put_ipc_ns(container_of(ns, struct ipc_namespace, ns));
}

static struct user_namespace *ipcns_owner(struct ns_common *ns)
{
    return container_of(ns, struct ipc_namespace, ns)->user_ns;
}

static int ipcns_install(struct nsset *set, struct ns_common *ns)
{
    struct ipc_namespace *ipc = container_of(ns, struct ipc_namespace, ns);
    if (!can_install_ns(ipc->user_ns)) return -EPERM;
    put_ipc_ns(set->nsproxy->ipc_ns);
    set->nsproxy->ipc_ns = get_ipc_ns(ipc == &init_ipc_ns ? NULL : ipc);
    return 0;
}

const struct proc_ns_operations ipcns_operations = {
    .name = "ipc", .type = CLONE_NEWIPC, .get = ipcns_get, .put = ipcns_put,
    .install = ipcns_install, .owner = ipcns_owner,
};

static struct ns_common *cgroupns_get(struct task_struct *task)
{
    struct cgroup_namespace *ns = NULL;
    task_lock(task);
    if (task->nsproxy) {
        ns = task->nsproxy->cgroup_ns;
        if (!ns) ns = &init_cgroup_ns;
        get_cgroup_ns(ns);
    }
    task_unlock(task);
    return ns ? &ns->ns : NULL;
}

static void cgroupns_put(struct ns_common *ns)
{
    put_cgroup_ns(container_of(ns, struct cgroup_namespace, ns));
}

static struct user_namespace *cgroupns_owner(struct ns_common *ns)
{
    return container_of(ns, struct cgroup_namespace, ns)->user_ns;
}

static int cgroupns_install(struct nsset *set, struct ns_common *ns)
{
    struct cgroup_namespace *cgroup = container_of(ns, struct cgroup_namespace, ns);
    if (!can_install_ns(cgroup->user_ns)) return -EPERM;
    put_cgroup_ns(set->nsproxy->cgroup_ns);
    set->nsproxy->cgroup_ns = cgroup == &init_cgroup_ns ? NULL : cgroup;
    get_cgroup_ns(set->nsproxy->cgroup_ns);
    return 0;
}

const struct proc_ns_operations cgroupns_operations = {
    .name = "cgroup", .type = CLONE_NEWCGROUP, .get = cgroupns_get, .put = cgroupns_put,
    .install = cgroupns_install, .owner = cgroupns_owner,
};
