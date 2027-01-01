/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/nsfs.h>
#include <reliefnt/uts.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/pid_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/sched.h>

/** @brief Join a mount, user, UTS, network, IPC or PID scope through an authentic namespace FD.
 * @param task Live caller; execution ownership keeps its FD table stable.
 * @param fd Descriptor number (not O_PATH or a pidfd).
 * @param type Zero or the matching namespace clone flag.
 * @return Zero or a negative descriptor, capability or namespace error.
 * Mount graph entry requires current-scope CAP_SYS_ADMIN and CAP_SYS_CHROOT,
 * plus CAP_SYS_ADMIN in the target graph's owning user scope.
 * User scope entry requires target CAP_SYS_ADMIN and exclusive thread/FS state.
 * UTS and network entry require local and owner CAP_SYS_ADMIN and retain FS sharing.
 * Existing sockets retain their creating network independently of task movement.
 */
int64_t syscall_setns(struct task *task, int32_t fd, uint32_t type)
{
    if (task_fd_descriptor_flags(task, fd) < 0) return -LINUX_EBADF;
    struct task_file *file = task_file_for_fd(task, fd);
    if (!file) return -LINUX_EINVAL; /* Existing PTY or implicit stdio. */
    if (file->flags & TASK_FILE_FLAG_PATH) return -LINUX_EBADF;
    uint32_t actual_type = nsfs_path_type(&file->path_ref);
    if (!actual_type || (type && type != actual_type)) return -LINUX_EINVAL;
    struct user_namespace *scope = NULL;
    if (nsfs_path_user_namespace(&file->path_ref, &scope))
        return sched_task_user_namespace_join(task, scope);
    struct uts_namespace *uts = NULL;
    if (nsfs_path_uts_namespace(&file->path_ref, &uts)) {
        if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
            !task_ns_capable(task, uts ? uts->user_ns : NULL, CAP_SYS_ADMIN)) return -LINUX_EPERM;
        struct uts_namespace *old = task->uts_ns;
        task->uts_ns = uts_namespace_get(uts);
        uts_namespace_put(old);
        return 0;
    }
    struct net_namespace *net = NULL;
    if (nsfs_path_net_namespace(&file->path_ref, &net)) {
        if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
            !task_ns_capable(task, net ? net->user_ns : NULL, CAP_SYS_ADMIN)) return -LINUX_EPERM;
        struct net_namespace *old = task->net_ns;
        task->net_ns = net_namespace_get(net);
        net_namespace_put(old);
        return 0;
    }
    struct ipc_namespace *ipc = NULL;
    if (nsfs_path_ipc_namespace(&file->path_ref, &ipc)) {
        if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
            !task_ns_capable(task, ipc_namespace_owner(ipc), CAP_SYS_ADMIN))
            return -LINUX_EPERM;
        ipc_namespace_install(task, ipc_namespace_get(ipc));
        return 0;
    }
    struct cgroup_namespace *cgroup = NULL;
    if (nsfs_path_cgroup_namespace(&file->path_ref, &cgroup)) {
        if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
            !task_ns_capable(task, cgroup_namespace_owner(cgroup), CAP_SYS_ADMIN))
            return -LINUX_EPERM;
        struct cgroup_namespace *old = task->cgroup_ns;
        task->cgroup_ns = cgroup_namespace_get(cgroup);
        cgroup_namespace_put(old);
        return 0;
    }
    struct pid_namespace *pid_ns = NULL;
    if (nsfs_path_pid_namespace(&file->path_ref, &pid_ns)) {
        if (!pid_ns) return -LINUX_EINVAL;
        if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
            !task_ns_capable(task, pid_ns->owner, CAP_SYS_ADMIN)) return -LINUX_EPERM;
        return sched_task_pid_namespace_join(task, pid_ns);
    }
    struct vfs_namespace *ns = nsfs_path_namespace(&file->path_ref);
    if (!ns) return -LINUX_EINVAL;
    if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
        !task_ns_capable(task, task->user_ns, CAP_SYS_CHROOT) ||
        !task_ns_capable(task, ns->user_ns, CAP_SYS_ADMIN)) return -LINUX_EPERM;
    return sched_task_fs_join_namespace(task, ns);
}
