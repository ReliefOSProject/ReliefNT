#ifndef RELIEFNT_PERMISSIONS_H
#define RELIEFNT_PERMISSIONS_H

#include <reliefnt/sched.h>
#include <reliefnt/storage.h>

#define FS_ACCESS_EXEC 1U
#define FS_ACCESS_WRITE 2U
#define FS_ACCESS_READ 4U

/** @brief Filesystem identity and effective DAC capabilities, without a task pointer. */
struct fs_access_cred {
    uint32_t uid, gid;
    uint64_t caps;
    struct group_info *groups; /**< Immutable list; retain it if the snapshot outlives the task access. */
};

/** @brief Borrow the credentials used by one mode authorization.
 * @param task Execution-owned source, NULL for trusted kernel access.
 * @param real_ids Select the real IDs and applicable permitted capabilities.
 * @return A value snapshot with a borrowed supplementary group list.
 * DAC capability overrides apply only to initial user namespace credentials.
 */
struct fs_access_cred fs_access_credentials(const struct task_struct *task,bool real_ids);
/** @brief Check normal DAC using only an inode type, mode and explicit credentials.
 * @param cred Borrowed snapshot whose optional group list remains live.
 * @param directory Whether directory search, rather than file execute, is requested.
 * @param value Borrowed inode ownership and mode.
 * @param access FS_ACCESS_* mask.
 * @return Zero or negative errno. No mount policy, allocation or I/O; safe
 * under a spinlock when callers stabilize metadata and credentials.
 */
int fs_permissions_check_mode(const struct fs_access_cred *cred,bool directory,
                              const struct reliefos_permissions *value,uint32_t access);

/** @brief Apply DAC and filesystem policy to an already retained object.
 * @param task Borrowed credentials, NULL for trusted kernel capability access.
 * @param path Borrowed held path, stable under execution ownership.
 * @param access FS_ACCESS_* mask; no pathname traversal is performed.
 * @param real_ids Select real IDs/permitted root capabilities for ordinary access(2) DAC.
 * @return Zero or negative errno. Mount policy precedes optional inode-specific
 * DAC; other inodes use mode/fsuid/capability checks. UID zero does not add capabilities.
 * Metadata I/O may sleep without graph locks; caller keeps the path pinned.
 */
int fs_permissions_check_path(const struct task_struct *task,const struct path *path,
                                 uint32_t access,bool real_ids);
/** @brief Change permissions on the exact retained inode after owner checks.
 * @param task Borrowed filesystem credentials, NULL for trusted kernel access.
 * @param path Held inode retaining its provider through metadata I/O.
 * @param mode New low permission/special bits; inode type is preserved.
 * @return Zero or negative errno. Honors readonly, CAP_FOWNER/CAP_FSETID and
 * group membership without resolving a displayed name or holding graph locks.
 */
int fs_permissions_chmod_path(const struct task_struct *task,const struct path *path,uint32_t mode);
/** @brief Change ownership on a retained inode using the common DAC policy.
 * @param task Borrowed credentials, NULL for trusted kernel access.
 * @param path Held inode retaining its provider through I/O.
 * @param uid New user ID, UINT32_MAX to retain it.
 * @param gid New group ID, UINT32_MAX to retain it.
 * @return Zero or negative errno. Honors readonly, CAP_CHOWN, owner/groups and
 * removal of set-ID bits; no namespace replay or graph lock across callbacks.
 */
int fs_permissions_chown_path(const struct task_struct *task,const struct path *path,uint32_t uid,uint32_t gid);
/** @brief Read/update synthetic inode metadata without global path lookup.
 * @param intrinsic Provider-owned intrinsic key, independent of mount location.
 * @param node Borrowed devfs/proc/sysfs node.
 * @param value Read result or new authorized metadata.
 * @param write True for a metadata update; proc/sysfs stay read-only.
 * @return Zero or negative errno. Caller serializes device metadata updates;
 * this does not authorize chmod/chown and never resolves a namespace path.
 */
int fs_virtual_permissions(const char *intrinsic,const struct storage_node *node,
                              struct reliefos_permissions *value,bool write);
/** @brief Authorize chmod on an implicit builtin virtual endpoint.
 * @param task Borrowed filesystem credentials, NULL for trusted kernel access.
 * @param intrinsic Borrowed provider key; never resolved as a pathname.
 * @param node Borrowed synthetic inode held by the endpoint admission.
 * @param mode New permission/special bits; the inode type is preserved.
 * @return Zero or negative metadata/authorization errno. Non-virtual nodes
 * return EOPNOTSUPP; no disk lookup or namespace fallback occurs. Caller owns
 * execution and endpoint lifetime; no graph/module lock spans callbacks.
 */
int fs_virtual_chmod(const struct task_struct *task,const char *intrinsic,
                         const struct storage_node *node,uint32_t mode);
/** @brief Authorize chown on an implicit builtin virtual endpoint.
 * @param task Borrowed filesystem credentials, NULL for trusted kernel access.
 * @param intrinsic Borrowed provider key; never resolved as a pathname.
 * @param node Borrowed synthetic inode held by the endpoint admission.
 * @param uid New user ID, UINT32_MAX preserves it.
 * @param gid New group ID, UINT32_MAX preserves it.
 * @return Zero or negative metadata/authorization errno. Uses common ownership
 * and set-ID rules, without a disk lookup or namespace fallback. Caller owns
 * execution and endpoint lifetime; no graph/module lock spans callbacks.
 */
int fs_virtual_chown(const struct task_struct *task,const char *intrinsic,
                         const struct storage_node *node,uint32_t uid,uint32_t gid);

/**
 * @brief Check filesystem or real primary and supplementary group membership.
 * @param task Borrowed task credentials, NULL for the kernel root-group default.
 * @param gid Group identity to compare.
 * @param real_ids Use the real primary gid instead of fsgid when true.
 * @return True for a matching group; a NULL task matches only gid zero.
 * @par Context
 * Execution-owned credential snapshot; no reference, allocation, user access or capability override.
 */
bool task_in_group(const struct task_struct *task, uint32_t gid, bool real_ids);
void task_groups_retain(struct group_info *groups);
/** @brief Drop an optional owned reference to an immutable supplementary group list.
 * @param groups Retained list (freed on its last reference), or NULL.
 */
void task_groups_put(struct group_info *groups);
void task_groups_release(struct task_struct *task);
/** @brief Atomically replace supplementary groups using global kernel GIDs.
 * @param task Execution-owned credentials whose old list remains live on error.
 * @param ids Resident input array, possibly unaligned; NULL when count is zero.
 * @param count Number of GIDs, at most 65536.
 * @return Zero or negative EINVAL/ENOMEM. Sorts global IDs, retaining duplicates.
 * Allocates one immutable list and releases the old reference only on success.
 */
int task_groups_set(struct task_struct *task, const uint32_t *ids, uint32_t count);
/** @brief Map and atomically replace a task's supplementary groups.
 * @param task Execution-owned credentials whose old list remains live on error.
 * @param ns Borrowed input namespace, NULL for global kernel IDs.
 * @param ids Resident local GID array, possibly unaligned; NULL for zero count.
 * @param count Number of GIDs, at most 65536.
 * @return Zero or negative EINVAL/ENOMEM. Rejects any unmapped or invalid GID
 * before publication, then sorts global IDs and retains duplicates.
 * Caller validates user memory and authorizes the operation before calling.
 */
int task_groups_set_mapped(struct task_struct *task, const struct user_namespace *ns,
                           const uint32_t *ids, uint32_t count);

#endif
