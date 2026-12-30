/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SYSV_PERMISSIONS_H
#define RELIEFNT_SYSV_PERMISSIONS_H

#include <linux/user_namespace.h>
#include <linux/ipc.h>
#include <linux/errno.h>

/** @brief Translate a temporary IPC status record into the caller namespace.
 * @param task Execution-owned caller with a retained user namespace.
 * @param permissions Writable output copy containing global IDs on entry.
 * Unmapped owner and creator IDs become 65534. Registry state is untouched.
 * No allocation, references, locks or user access occur.
 */
static inline void sysv_permissions_to_user(const struct task_struct *task,
                                            struct ipc64_perm *permissions)
{
    permissions->uid = user_namespace_id_from_kernel_munged(task->user_ns, false, permissions->uid);
    permissions->gid = user_namespace_id_from_kernel_munged(task->user_ns, true, permissions->gid);
    permissions->cuid = user_namespace_id_from_kernel_munged(task->user_ns, false, permissions->cuid);
    permissions->cgid = user_namespace_id_from_kernel_munged(task->user_ns, true, permissions->cgid);
}

/** @brief Apply IPC_SET only after both namespace-local owner IDs are valid.
 * @param task Execution-owned caller with a retained user namespace.
 * @param input Kernel copy of the caller's requested permissions.
 * @param permissions Registry permissions, serialized by execution ownership.
 * @return Zero, or -EINVAL without mutation for an unmapped or invalid ID.
 * Caller checks object ownership and resource limits first. Creator IDs and
 * mode bits outside 0777 are retained. No allocation, locks or user access.
 */
static inline int sysv_permissions_update(const struct task_struct *task,
                                           const struct ipc64_perm *input,
                                           struct ipc64_perm *permissions)
{
    uint32_t uid = user_namespace_id_to_kernel(task->user_ns, false, input->uid);
    uint32_t gid = user_namespace_id_to_kernel(task->user_ns, true, input->gid);
    if (uid == UINT32_MAX || gid == UINT32_MAX) return -LINUX_EINVAL;
    permissions->uid = uid;
    permissions->gid = gid;
    permissions->mode = (permissions->mode & ~0777u) | (input->mode & 0777);
    return 0;
}

#endif
