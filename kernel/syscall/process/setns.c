/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/nsfs.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/sched.h>

/** @brief Join a mount graph through an authentic namespace FD.
 * @param task Live caller; execution ownership keeps its FD table stable.
 * @param fd Descriptor number (not O_PATH or a pidfd).
 * @param type Zero or CLONE_NEWNS.
 * @return Zero or a negative descriptor, capability or graph error.
 * Mount graph entry requires CAP_SYS_ADMIN and CAP_SYS_CHROOT in the initial user namespace.
 */
int64_t syscall_setns(struct task *task, int32_t fd, uint32_t type)
{
    if (task_fd_descriptor_flags(task, fd) < 0) return -LINUX_EBADF;
    struct task_file *file = task_file_for_fd(task, fd);
    if (!file) return -LINUX_EINVAL; /* Existing PTY or implicit stdio. */
    if (file->flags & TASK_FILE_FLAG_PATH) return -LINUX_EBADF;
    if (type && type != CLONE_NEWNS) return -LINUX_EINVAL;
    struct vfs_namespace *ns = nsfs_path_namespace(&file->path_ref);
    if (!ns) return -LINUX_EINVAL;
    const uint64_t required = (1ULL << CAP_SYS_ADMIN) | (1ULL << CAP_SYS_CHROOT);
    /* Existing mount graphs are owned by the initial user namespace. */
    if ((task_initial_capabilities(task) & required) != required) return -LINUX_EPERM;
    return sched_task_fs_join_namespace(task, ns);
}
