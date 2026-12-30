/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/** @copydoc sched_task_user_namespace_create */
int sched_task_user_namespace_create(const struct task_struct *task, struct user_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    if (!task) return -LINUX_EINVAL;
    if (user_namespace_id_from_kernel(task->user_ns, false, task->euid) == UINT32_MAX ||
        user_namespace_id_from_kernel(task->user_ns, true, task->egid) == UINT32_MAX)
        return -LINUX_EPERM;

    struct path root = {0};
    int rc = vfs_namespace_root(sched_task_namespace(task), &root);
    if (rc) return rc;
    bool chrooted = !vfs_path_equal(&root, &sched_task_paths(task)->root);
    vfs_path_put(&root);
    if (chrooted) return -LINUX_EPERM;
    return user_namespace_create(task, out);
}

/** @copydoc sched_task_user_namespace_install */
void sched_task_user_namespace_install(struct task_struct *task, struct user_namespace *ns)
{
    const uint64_t capabilities = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1;
    struct user_namespace *old = task->user_ns;
    bool subset = old == ns && !(capabilities & ~task->cap_permitted);
    for (const struct user_namespace *scope = ns; scope; scope = scope->parent) {
        if (scope->parent == old && __kuid_val(scope->owner) == task->euid) {
            subset = true;
            break;
        }
    }
    if (!subset) {
        sched_task_mm(task)->nondumpable = true;
        task->pdeath_signal = 0;
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    task->user_ns = ns;
    task->securebits = 0;
    task->cap_inheritable = 0;
    task->cap_ambient = 0;
    task->cap_permitted = capabilities;
    task->cap_effective = capabilities;
    task->cap_bset = capabilities;
    put_user_ns(old);
}

/** @copydoc sched_task_namespaces_unshare */
int sched_task_namespaces_unshare(struct task_struct *task, uint64_t flags)
{
    bool new_user = (flags & CLONE_NEWUSER) != 0;
    bool new_mount = (flags & CLONE_NEWNS) != 0;
    bool new_pid = (flags & CLONE_NEWPID) != 0;
    bool new_uts = (flags & CLONE_NEWUTS) != 0;
    bool new_net = (flags & CLONE_NEWNET) != 0;
    bool new_ipc = (flags & CLONE_NEWIPC) != 0;
    bool new_cgroup = (flags & CLONE_NEWCGROUP) != 0;
    if (new_user && thread_group_pending(sched_task_tgid(task), task)) return -LINUX_EINVAL;
    if (!new_user && (new_mount || new_pid || new_uts || new_net || new_ipc || new_cgroup) &&
        !task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN)) return -LINUX_EPERM;
    struct user_namespace *ns = NULL;
    struct task_fs_paths paths = {};
    struct nsproxy *new = NULL;
    int rc = new_user ? sched_task_user_namespace_create(task, &ns) : 0;
    if (rc) return rc;
    if (new_mount || new_pid || new_uts || new_net || new_ipc || new_cgroup) {
        new = create_new_namespaces(flags, task, new_user ? ns : task->user_ns, &paths);
        if (IS_ERR(new)) {
            put_user_ns(ns);
            return PTR_ERR(new);
        }
    }
    if (new_user || new_mount || (flags & CLONE_FS))
        sched_task_fs_unshare(task, new_mount ? &paths : NULL);
    if (new_ipc || (flags & CLONE_SYSVSEM)) {
        task_sysv_sem_exit(task);
        task_sysv_msg_cancel(task);
    }
    if (new) switch_task_namespaces(task, new);
    if (new_user) sched_task_user_namespace_install(task, ns);
    return 0;
}

/** @copydoc sched_task_user_namespace_join */
int sched_task_user_namespace_join(struct task_struct *task, struct user_namespace *ns)
{
    if (task->user_ns == ns || thread_group_pending(sched_task_tgid(task), task) ||
        (task->shared_fs && task->shared_fs->references != 1)) return -LINUX_EINVAL;
    if (!task_ns_capable(task, ns, CAP_SYS_ADMIN)) return -LINUX_EPERM;
    sched_task_user_namespace_install(task, get_user_ns(ns));
    return 0;
}
