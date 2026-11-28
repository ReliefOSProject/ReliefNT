/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NSFS_H
#define RELIEFNT_NSFS_H
#include <stddef.h>

struct vfs_namespace;
struct vfs_path;

/** @brief Create a detached nsfs path retaining the actual mount graph.
 * @param ns Borrowed live graph, stable under execution ownership.
 * @param out Required empty destination for one owned namespace handle.
 * @return Zero or negative errno; failure leaves the output empty.
 */
int nsfs_create_path(struct vfs_namespace *ns, struct vfs_path *out);

/** @brief Identify the mount graph from an authentic retained nsfs inode.
 * @param path Borrowed held path under execution ownership, nullable.
 * @return Borrowed graph valid while the path is held, or NULL for another
 * inode. Recorded names, device numbers and OFD kinds do not confer authority.
 */
struct vfs_namespace *nsfs_path_namespace(const struct vfs_path *path);

/** @brief Generate a namespace magic-link label without allocating a handle.
 * @param ns Borrowed live graph, nullable.
 * @param buffer Required output, not NUL-terminated.
 * @param capacity Maximum bytes to copy.
 * @return Number of bytes copied (possibly truncated), or negative errno.
 */
int nsfs_readlink(const struct vfs_namespace *ns, char *buffer, size_t capacity);
#endif
