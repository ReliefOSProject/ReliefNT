/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/nsfs.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/sched.h>

/** @brief Join a mount graph or user scope through an authentic namespace FD.
 * @param task Live caller; execution ownership keeps its FD table stable.
 * @param fd Descriptor number (not O_PATH or a pidfd).
 * @param type Zero, CLONE_NEWNS or CLONE_NEWUSER matching the held inode.
 * @return Zero or a negative descriptor, capability or namespace error.
 * Mount graph entry requires current-scope CAP_SYS_ADMIN and CAP_SYS_CHROOT,
 * plus CAP_SYS_ADMIN in the target graph's owning user scope.
 * User scope entry requires target CAP_SYS_ADMIN and exclusive thread/FS state.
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
    struct vfs_namespace *ns = nsfs_path_namespace(&file->path_ref);
    if (!ns) return -LINUX_EINVAL;
    if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN) ||
        !task_ns_capable(task, task->user_ns, CAP_SYS_CHROOT) ||
        !task_ns_capable(task, ns->user_ns, CAP_SYS_ADMIN)) return -LINUX_EPERM;
    return sched_task_fs_join_namespace(task, ns);
}
