/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NSFS_H
#define RELIEFNT_NSFS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct vfs_namespace;
struct vfs_path;
struct user_namespace;
struct uts_namespace;
struct net_namespace;
struct pid_namespace;
struct ipc_namespace;
struct cgroup_namespace;

/** @brief Create a detached nsfs path retaining the actual mount graph.
 * @param ns Borrowed live graph, stable under execution ownership.
 * @param out Required empty destination for one owned namespace handle.
 * @return Zero or negative errno; failure leaves the output empty.
 */
int nsfs_create_path(struct vfs_namespace *ns, struct vfs_path *out);

/** @brief Create an authentic nsfs path retaining a user namespace.
 * @param ns Borrowed live scope, NULL selects the permanent initial scope.
 * @param out Required empty destination receiving one owned path.
 * @return Zero or negative errno, with an empty output on failure.
 * Execution ownership required; takes one scope reference until final close.
 */
int nsfs_create_user_path(struct user_namespace *ns, struct vfs_path *out);

/** @brief Create an authentic nsfs path retaining a UTS namespace.
 * @param ns Borrowed live scope, NULL for the permanent initial scope.
 * @param out Required empty destination receiving one owned path.
 * @return Zero or negative errno; failure leaves the output empty.
 * Execution ownership required. The path retains the scope until final close.
 */
int nsfs_create_uts_path(struct uts_namespace *ns, struct vfs_path *out);

/** @brief Create an authentic nsfs path retaining a network namespace.
 * @param ns Borrowed live network, NULL for the permanent initial network.
 * @param out Required empty destination receiving one owned path.
 * @return Zero or negative errno; failure leaves the output empty.
 * Execution ownership required. Final path release drops the retained network.
 */
int nsfs_create_net_path(struct net_namespace *ns, struct vfs_path *out);
/** @brief Create an authentic nsfs handle retaining a PID namespace. */
int nsfs_create_pid_path(struct pid_namespace *ns, struct vfs_path *out);
/** @brief Create an authentic nsfs handle retaining an IPC namespace. */
int nsfs_create_ipc_path(struct ipc_namespace *ns, struct vfs_path *out);
/** @brief Create an authentic nsfs handle retaining a cgroup namespace. */
int nsfs_create_cgroup_path(struct cgroup_namespace *ns, struct vfs_path *out);

/** @brief Identify the mount graph from an authentic retained nsfs inode.
 * @param path Borrowed held path under execution ownership, nullable.
 * @return Borrowed graph valid while the path is held, or NULL for another
 * inode. Recorded names, device numbers and OFD kinds do not confer authority.
 */
struct vfs_namespace *nsfs_path_namespace(const struct vfs_path *path);

/** @brief Identify a user scope through an authentic retained nsfs inode.
 * @param path Borrowed path under execution ownership, nullable.
 * @param out Required borrowed scope output, NULL for the initial scope.
 * @return True for an authentic user handle. False clears the output.
 * The returned scope stays live while the path is held.
 */
bool nsfs_path_user_namespace(const struct vfs_path *path, struct user_namespace **out);

/** @brief Identify a UTS scope through an authentic retained nsfs inode.
 * @param path Borrowed held path under execution ownership, nullable.
 * @param out Required borrowed output, NULL for the initial scope.
 * @return True for a UTS handle; false clears the output.
 * The held path keeps the returned scope live.
 */
bool nsfs_path_uts_namespace(const struct vfs_path *path, struct uts_namespace **out);

/** @brief Identify a network through an authentic retained nsfs inode.
 * @param path Borrowed held path under execution ownership, nullable.
 * @param out Required borrowed output, NULL for the permanent initial network.
 * @return True for a network handle; false clears the output.
 * The held path keeps the returned network live.
 */
bool nsfs_path_net_namespace(const struct vfs_path *path, struct net_namespace **out);
/** @brief Identify a PID namespace handle, including the initial namespace. */
bool nsfs_path_pid_namespace(const struct vfs_path *path, struct pid_namespace **out);
/** @brief Identify an IPC namespace handle, including the initial namespace. */
bool nsfs_path_ipc_namespace(const struct vfs_path *path, struct ipc_namespace **out);
/** @brief Identify a cgroup namespace handle, including the initial namespace. */
bool nsfs_path_cgroup_namespace(const struct vfs_path *path, struct cgroup_namespace **out);

/** @brief Authenticate an nsfs inode and query its namespace type.
 * @param path Borrowed held path under execution ownership, nullable.
 * @return The namespace type's clone flag, or zero for another inode.
 * No allocation, references, user access or textual name resolution.
 */
uint32_t nsfs_path_type(const struct vfs_path *path);

/** @brief Generate a namespace magic-link label without allocating a handle.
 * @param ns Borrowed live graph, nullable, under execution ownership.
 * @param buffer Required output, not NUL-terminated.
 * @param capacity Maximum bytes to copy.
 * @return Number of bytes copied (possibly truncated), or negative errno.
 */
int nsfs_readlink(struct vfs_namespace *ns, char *buffer, size_t capacity);

/** @brief Generate a user namespace magic-link label without allocating.
 * @param ns Borrowed scope, NULL selects the initial scope.
 * @param buffer Required output, not NUL-terminated.
 * @param capacity Maximum bytes to copy.
 * @return Copied byte count, possibly truncated, or negative errno.
 * Execution ownership serializes lazy inode identity assignment.
 */
int nsfs_user_readlink(struct user_namespace *ns, char *buffer, size_t capacity);

/** @brief Render a UTS magic-link label without allocating a handle.
 * @param ns Borrowed scope, NULL for the initial scope.
 * @param buffer Required output, without NUL. @param capacity Maximum bytes.
 * @return Copied byte count, possibly truncated, or negative errno.
 * Execution ownership serializes lazy inode identity assignment.
 */
int nsfs_uts_readlink(struct uts_namespace *ns, char *buffer, size_t capacity);

/** @brief Render a network magic-link label without allocating a handle.
 * @param ns Borrowed network, NULL for the permanent initial network.
 * @param buffer Required output, without NUL. @param capacity Maximum bytes.
 * @return Copied byte count, possibly truncated, or negative errno.
 * Execution ownership serializes lazy inode identity assignment.
 */
int nsfs_net_readlink(struct net_namespace *ns, char *buffer, size_t capacity);
/** @brief Render a PID namespace magic-link label without allocating. */
int nsfs_pid_readlink(struct pid_namespace *ns, char *buffer, size_t capacity);
/** @brief Render an IPC namespace magic-link label without allocating. */
int nsfs_ipc_readlink(struct ipc_namespace *ns, char *buffer, size_t capacity);
/** @brief Render a cgroup namespace magic-link label without allocating. */
int nsfs_cgroup_readlink(struct cgroup_namespace *ns, char *buffer, size_t capacity);
#endif
