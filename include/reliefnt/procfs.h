/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PROCFS_H
#define RELIEFNT_PROCFS_H
#include <reliefnt/mount.h>

struct pid_namespace;

/** @brief Create an independently owned proc filesystem mount.
 * @param out Empty output receiving one detached mount, empty on failure.
 * @return Zero or negative errno, with balanced key/PID/context rollback.
 * Task context under execution ownership. Inodes retain PID identities; names
 * inside proc remain independent of namespace attachment, overmount or MS_MOVE.
 */
int proc_create_vfs_mount(struct vfs_mount **out);

/** @brief Validate proc mount options without changing an instance.
 * @param options Comma-separated options, nullable for defaults.
 * @return Zero or EINVAL for an unsupported or malformed option.
 */
int proc_validate_mount_options(const char *options);

/** @brief Create an independent proc filesystem with selected visibility policy.
 * @param options Comma-separated proc options, nullable for defaults.
 * @param out Empty output receiving a detached mount, empty on failure.
 * @return Zero or negative errno with all mount and identity references balanced.
 * Task context under execution ownership; cloned attachments share the policy.
 */
int proc_create_vfs_mount_options(const char *options,struct vfs_mount **out);
/** @brief Create a proc filesystem with a pinned PID view and visibility policy.
 * @param namespace Borrowed PID namespace; NULL selects the initial namespace.
 * @param options Comma-separated options, nullable for defaults.
 * @param out Empty output receiving an owned detached mount, empty on failure.
 * @return Zero or negative errno with all candidate references released on failure.
 * The successful instance retains the namespace until its final reference ends.
 * Its PID view is independent of later caller namespace changes.
 */
int proc_create_vfs_mount_in_namespace(struct pid_namespace *namespace,
                                      const char *options,struct vfs_mount **out);
#endif
