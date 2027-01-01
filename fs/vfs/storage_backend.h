/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_VFS_STORAGE_BACKEND_H
#define RELIEFNT_VFS_STORAGE_BACKEND_H
#include <reliefnt/mount.h>
struct storage_volume;
/* Execution-owned backing queries/retirement; the root pin is the mount's
 * single native inode reference. No name lookup or scheduler-table scan. */
bool storage_inode_volume_other_users(uint32_t volume,const struct storage_inode_ref *root);
bool storage_inode_volume_writers(uint32_t volume);
/** @brief Check for any swap claim on a native volume.
 * @param volume Native volume identity. @return True if a claim exists.
 * Caller owns the execution transaction.
 */
bool storage_inode_volume_swap_active(uint32_t volume);
/** @brief Drop a native mount membership after its VFS finish succeeds.
 * @param volume Borrowed live context, nullable. The last managed membership
 * can retire the context; the caller must not use it after the put.
 * Caller holds execution ownership; no graph/module lock spans cleanup.
 */
void storage_volume_mount_put(struct storage_volume *volume);
/** @brief Look up one component in an already selected filesystem directory.
 * @param context Borrowed storage volume, pinned by its VFS mount.
 * @param parent Borrowed directory node belonging to that volume.
 * @param name Borrowed component; no global pathname resolution.
 * @param out Metadata output, retained separately by the caller if needed.
 * @return Zero or negative errno; execution transaction required across I/O.
 */
int storage_backend_lookup(void *context,const struct storage_node *parent,
                               const char *name,struct storage_node *out);
/** @brief Perform a VFS-owned lookup, preserving the private pre-I/O marker.
 * @param context Borrowed volume. @param parent Held directory inode.
 * @param name Component. @param out Metadata output.
 * @return Zero, errno or the internal native-workspace reclaim marker. The
 * marker is converted to ENOMEM when storage is already reserved; the caller
 * must otherwise either retain a scoped walker or convert it to ENOMEM.
 */
int storage_backend_lookup_vfs(void *context,const struct storage_node *parent,
                               const char *name,struct storage_node *out);
/** @brief Read or change inode metadata using retained inode and parent objects.
 * @param context Borrowed mount volume.
 * @param path Borrowed held path belonging to that volume.
 * @param value Metadata result or new authorized mode/uid/gid.
 * @param write True to store, false to query.
 * @return Zero or negative errno; caller owns execution transaction and all
 * credential checks. No global namespace pathname is resolved.
 */
int storage_backend_permissions(void *context,const struct vfs_path *path,
                                  struct reliefos_permissions *value,bool write);
/* All below are explicit backing operations under execution ownership. */
/* Roll back only a just-created internal/user member, never an old record. */
/** @brief Create an authorized native inode before publishing its VFS dentry.
 * @param context Borrowed pinned instance. @param parent Actual directory.
 * @param name Validated component. @param type Authorized Linux inode type.
 * @param value Borrowed authorized ownership/mode. @param target Optional symlink target.
 * @param umask Creation mask when no default ACL applies.
 * @param out Required node output. @param pin Optional owned inode-pin output.
 * @return Zero or input/readonly/native/metadata errno. Execution ownership
 * required; creation and publication-pin failures roll back before
 * exposing a dentry; no graph/module lock spans provider I/O.
 */
int storage_backend_create_node(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                                   const struct reliefos_permissions *value,const char *target,uint32_t umask,
                                   struct storage_node *out,void **pin);
int storage_backend_create_tmpfile(void *context,const struct storage_node *parent,
                                      const struct reliefos_permissions *value,uint32_t umask,
                                      struct storage_node *out,void **pin);
/** @brief Create an authorized device inode with the normal publication rollback.
 * @param context Borrowed native instance. @param parent Actual directory.
 * @param name Validated component. @param type S_IFCHR or S_IFBLK.
 * @param value Final owner/mode. @param device Encoded Linux rdev.
 * @param umask Creation mask when no default ACL applies.
 * @param out Required created node. @param pin Optional owned inode pin.
 * @return Zero or negative errno. Execution ownership is required, and no
 * graph lock spans provider I/O. Failure rolls back an unpublished member.
 */
int storage_backend_create_device(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                                  const struct reliefos_permissions *value,uint32_t device,uint32_t umask,
                                  struct storage_node *out,void **pin);
/**
 * @brief Best-effort native disk access-time update for this exact attachment.
 * @param context Borrowed live native storage instance pinned by its mount.
 * @param node Borrowed actual retained regular/directory inode in that instance.
 * @param mount_flags Effective attachment and shared-superblock flags for this access.
 * @return None. Metadata failures never replace a completed read/readdir result.
 * Readonly/noatime/nodiratime suppress I/O; relatime uses mtime/ctime or a full
 * day and strict access uses each native codec's time precision. Existing tmpfs
 * uses its own inode policy; immutable ISO records are never changed.
 * Storage execution ownership is required. A synchronous nested I/O scope
 * preserves outer admission and mutation state; no graph/module callback lock
 * spans native metadata I/O and no path is reconstructed from a display name.
 */
void storage_backend_access(void *context,const struct storage_node *node,uint64_t mount_flags);
/** @brief Report metadata of the actual retained filesystem object.
 * @param context Borrowed pinned native volume. @param path Required retained path.
 * @param out Required caller-owned stat buffer, unspecified on provider error.
 * @return Zero or negative validation/metadata errno. Cluster timestamps and
 * permissions belong to the generation-stamped held inode, including orphans;
 * no removed directory slot or displayed name is used as identity. Caller owns
 * execution; native I/O occurs without graph/module callback locks.
 */
int storage_backend_getattr(void *context,const struct vfs_path *path,struct linux_stat_abi *out);
int storage_backend_statfs(void *context,const struct storage_node *node,struct linux_statfs_abi *out);
int storage_backend_write(void *context,struct storage_node *node,uint64_t offset,
                             const void *bytes,uint32_t length,uint32_t *written);
int storage_backend_truncate(void *context,struct storage_node *node,uint64_t length);
int storage_backend_fallocate(void *context,struct storage_node *node,uint32_t mode,uint64_t offset,uint64_t length);
int storage_backend_sync(void *context,const struct storage_node *node,bool filesystem,bool data_only);
int storage_backend_utimens(void *context,const struct storage_node *node,const struct linux_timespec *atime,
                            const struct linux_timespec *mtime);
bool storage_backend_same_node(void *context,const struct storage_node *left,const struct storage_node *right);
/** @brief Remove a verified retained member through its selected native provider.
 * @param context Borrowed pinned instance. @param path Retained victim/parent.
 * @param directory Select rmdir, otherwise unlink.
 * @return Zero or validation/readonly/stale/native errno. Caller authorizes;
 * execution ownership required; open backing remains pinned, no callback lock.
 */
int storage_backend_remove_node(void *context,const struct vfs_path *path,bool directory);
/** @brief Rename retained operands.
 * @param context Borrowed pinned instance. @param source Actual source member.
 * @param parent Destination directory. @param name Validated new component.
 * @param target Optional replacement. @param committed Required native commit output.
 * @return Zero or validation/readonly/native/metadata errno. Execution ownership
 * required; committed stays true on later persistence error and no callback
 * lock spans I/O. Graph operands and implementation remain owned by caller.
 */
int storage_backend_rename_node(void *context,const struct vfs_path *source,const struct vfs_path *parent,
                                   const char *name,const struct vfs_path *target,bool *committed);
/** @brief Publish a hard link through the selected native inode operation.
 * @param context Borrowed pinned instance. @param source Actual source inode.
 * @param parent Retained destination directory. @param name Validated component.
 * @return Zero or validation/readonly/unsupported/native errno. Caller authorizes;
 * execution/mutation admission required, no graph/module lock spans I/O.
 */
int storage_backend_link_node(void *context,const struct storage_node *source,
                                 const struct storage_node *parent,const char *name);
int storage_backend_link_tmpfile_node(void *context,const struct storage_node *source,
                                         const struct storage_node *parent,const char *name);
/** @brief Pin a mounted backend root for the referenced VFS namespace.
 * @param volume Initialized disk/tmpfs/ISO backend, borrowed for mount lifetime.
 * @param owner Optional explicit admission owner; NULL selects the type/table owner.
 * @param out Receives one owned detached mount; NULL on failure.
 * @return Zero or negative errno, including EOPNOTSUPP until a backend has real
 * inode-lifetime support. Execution transaction required; backend I/O may wait.
 */
int storage_create_vfs_mount(struct storage_volume *volume,struct module *owner,
                               struct vfs_mount **out);
#endif
