/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <linux/proc_ns.h>
#include <linux/nsproxy.h>
#include <linux/errno.h>
#include <linux/sched.h>
#include <linux/err.h>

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
int64_t syscall_setns(struct task_struct *task, int32_t fd, uint32_t type)
{
    if (task_fd_descriptor_flags(task, fd) < 0) return -LINUX_EBADF;
    struct task_file *file = task_file_for_fd(task, fd);
    if (!file) return -LINUX_EINVAL; /* Existing PTY or implicit stdio. */
    if (file->flags & TASK_FILE_FLAG_PATH) return -LINUX_EBADF;
    if (!proc_ns_file(&file->filp)) return -EINVAL;
    struct ns_common *ns = get_proc_ns(file_inode(&file->filp));
    if (type && type != (uint32_t)ns->ops->type) return -EINVAL;
    struct nsproxy *new = create_new_namespaces(0, task, task->user_ns, NULL);
    if (IS_ERR(new)) return PTR_ERR(new);
    struct nsset set = { .flags = ns->ops->type, .nsproxy = new };
    int err = ns->ops->install(&set, ns);
    if (err) {
        put_nsproxy(new);
        return err;
    }
    if (set.flags & CLONE_NEWIPC) {
        task_sysv_sem_exit(task);
        task_sysv_msg_cancel(task);
    }
    switch_task_namespaces(task, new);
    return 0;
}
