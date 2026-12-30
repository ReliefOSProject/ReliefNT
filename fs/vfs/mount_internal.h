/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_VFS_MOUNT_INTERNAL_H
#define RELIEFNT_VFS_MOUNT_INTERNAL_H
#include <reliefnt/mount.h>
#include <reliefnt/module.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>
#include <reliefnt/fsnotify_vfs.h>
#include <linux/inotify.h>

struct vfs_lookup_cache_entry;

/** @brief A provider's private capture and the path it owns until final close. */
struct vfs_open_file {struct path path;void *state;};

/** @brief Publish one committed change to a live mount graph.
 * @param ns Borrowed graph under execution ownership, NULL is ignored.
 * Advances its mount-view generation and wakes poll waiters without allocation.
 */
void vfs_namespace_changed(struct mnt_namespace *ns);

#include <linux/dcache.h>
#include "../mount.h"
/** @brief Read the VFS-wide attachment ID cursor under execution ownership.
 * @return Next unassigned mount ID, or zero after exhaustion. Failing a mount
 * publication or snapshot never advances this cursor.
 */
uint64_t vfs_mount_next_id(void);
/** @brief Discard an unpublished boot graph under exclusive execution.
 * @param ns Builder-owned initial namespace, without external users.
 * Drops graph-owned paths and attempts final backend teardown immediately;
 * only a failed finish is deferred. Not for published namespace removal.
 */
void vfs_namespace_abort_bootstrap(struct mnt_namespace *ns);
/** @brief Read the VFS-wide peer group ID cursor under execution ownership.
 * @return Next unassigned peer group, or zero after exhaustion. Only a
 * successful propagation change or mount transaction advances it.
 */
uint64_t vfs_mount_next_peer_id(void);
/** @brief Find the nearest upstream group represented below a viewing root.
 * @param mount Live attachment whose weak master chain is borrowed.
 * @param root Retained viewing root in the same namespace as mount.
 * @return The group's global ID, or zero if none is visible in this view.
 * Execution ownership required; no I/O, references or allocations.
 */
int vfs_mount_root_name(const struct mnt_namespace *ns, const struct path *mount_root,
                        char *buffer, size_t capacity);
uint64_t vfs_mount_dominating_group(const struct mount *mount,const struct path *root);
bool vfs_path_valid(const struct path *path);
/** @brief Admit a held path for pathname access, not mount topology changes.
 * @param ns Borrowed execution-owned lookup namespace.
 * @param path Borrowed retained path, nullable.
 * @return True for a member, an explicitly exposed unpublished mount, or a
 * previously attached mount now detached. Other unpublished mounts and live
 * mounts in an unrelated namespace are excluded.
 */
static inline bool vfs_path_walkable(const struct mnt_namespace *ns,const struct path *path)
{
    return ns && vfs_path_valid(path) && (real_mount(path->mnt)->mnt_ns==ns || real_mount(path->mnt)->lazy_detached ||
        (!real_mount(path->mnt)->mnt_ns && real_mount(path->mnt)->exposed_detached));
}
/** @brief Normalize supported attachment input independently of its backend.
 * @param flags Native MS inputs; unsupported bits have no representation here.
 * @return Canonical mount bits. Strictatime clears both noatime and relatime,
 * matching Linux; nodiratime remains independent. Pure execution-owned helper.
 */
static inline uint64_t vfs_policy_bits(uint64_t flags)
{
    uint64_t policy=flags&VFS_MOUNT_POLICY_MASK;
    if(flags&MS_STRICTATIME)policy&=~(MS_NOATIME|MS_RELATIME);
    return policy;
}
/* The attachment stores MNT_* only. Translate at the mount(2) and
 * /proc boundaries where Linux exposes MS_* values. */
static inline unsigned int mount_flags_from_ms(uint64_t ms)
{
    return ((ms & MS_RDONLY) ? MNT_READONLY : 0) |
           ((ms & MS_NOSUID) ? MNT_NOSUID : 0) |
           ((ms & MS_NODEV) ? MNT_NODEV : 0) |
           ((ms & MS_NOEXEC) ? MNT_NOEXEC : 0) |
           ((ms & MS_NOATIME) ? MNT_NOATIME : 0) |
           ((ms & MS_NODIRATIME) ? MNT_NODIRATIME : 0) |
           ((ms & MS_RELATIME) ? MNT_RELATIME : 0) |
           ((ms & MS_NOSYMFOLLOW) ? MNT_NOSYMFOLLOW : 0);
}

static inline uint64_t mount_flags_to_ms(const struct mount *mount)
{
    unsigned int f = mount->mnt.mnt_flags;
    return ((f & MNT_READONLY) ? MS_RDONLY : 0) |
           ((f & MNT_NOSUID) ? MS_NOSUID : 0) |
           ((f & MNT_NODEV) ? MS_NODEV : 0) |
           ((f & MNT_NOEXEC) ? MS_NOEXEC : 0) |
           ((f & MNT_NOATIME) ? MS_NOATIME : 0) |
           ((f & MNT_NODIRATIME) ? MS_NODIRATIME : 0) |
           ((f & MNT_RELATIME) ? MS_RELATIME : 0) |
           ((f & MNT_NOSYMFOLLOW) ? MS_NOSYMFOLLOW : 0);
}

static inline bool can_change_locked_flags(const struct mount *mount, unsigned int flags)
{
    unsigned int locked = mount->mnt.mnt_flags;
    unsigned int mask = ((locked & MNT_LOCK_READONLY) ? MNT_READONLY : 0) |
                        ((locked & MNT_LOCK_NOSUID) ? MNT_NOSUID : 0) |
                        ((locked & MNT_LOCK_NODEV) ? MNT_NODEV : 0) |
                        ((locked & MNT_LOCK_NOEXEC) ? MNT_NOEXEC : 0) |
                        ((locked & MNT_LOCK_ATIME) ? MNT_ATIME_MASK : 0);
    return !((locked ^ flags) & mask);
}

static inline void set_mount_flags(struct mount *mount, uint64_t ms)
{
    mount->mnt.mnt_flags = (mount->mnt.mnt_flags & ~MNT_USER_SETTABLE_MASK) | mount_flags_from_ms(ms);
}

/** @brief Query shared backend flags without importing attachment policy.
 * @param mount Borrowed valid mount retaining its provider code/context.
 * @return Supported shared flags, or zero without a callback. Pure callback
 * query under execution ownership; no allocation, I/O or ownership change.
 */
static inline uint64_t vfs_super_flags(const struct mount *mount)
{
    return mount->ops->mount_flags ? mount->ops->mount_flags(mount->context)&VFS_SUPER_POLICY_MASK : 0;
}
#ifdef RELIEFNT_FSNOTIFY_VFS_IMPLEMENTATION
#define VFS_NOTIFY_INTERNAL
#else
#define VFS_NOTIFY_INTERNAL __attribute__((weak))
#endif
/** @brief Track a constructed mount without holding a reference.
 * @param mount Borrowed constructed mount with a live backend.
 * Execution writer is required; remove the weak entry before provider teardown.
 */
void vfs_notify_mount_created(struct mount *mount) VFS_NOTIFY_INTERNAL;
/** @brief Remove a final mount from the registry and invalidate its domain.
 * @param mount Borrowed retiring mount after successful provider finish.
 * Execution writer is required; invalidation occurs only for the last live
 * mount in its provider domain, before backend code or context is destroyed.
 */
void vfs_notify_mount_retired(struct mount *mount) VFS_NOTIFY_INTERNAL;
/** @brief Track a retained dentry without holding a reference.
 * @param mount Borrowed live mount owning the dentry.
 * @param dentry Borrowed retained dentry, removed before its final release.
 * Execution writer is required; the weak registry acquires no references.
 */
void vfs_notify_dentry_created(struct mount *mount,struct dentry *dentry) VFS_NOTIFY_INTERNAL;
/** @brief Invalidate a terminal inode when its final cached alias retires.
 * @param mount Borrowed live mount with provider code and context still present.
 * @param dentry Borrowed final alias immediately before backend release.
 * Execution writer is required; registry removal transfers no object ownership.
 */
void vfs_notify_dentry_retired(struct mount *mount,struct dentry *dentry) VFS_NOTIFY_INTERNAL;
/** @brief Mark all cached aliases for a last-link inode as terminal.
 * @param path Borrowed retained inode path, or NULL.
 * @param recheck True when uncertain link count needs a final nlink query.
 * Execution writer is required; marked weak aliases acquire no references.
 */
void vfs_notify_terminal(const struct path *path,bool recheck) VFS_NOTIFY_INTERNAL;
/** @brief Check whether any notification watches currently exist.
 * @return True if at least one watch is live. Execution writer is required;
 * the scalar query acquires no provider, path, mount, or inode reference.
 */
bool vfs_notify_interested(void) VFS_NOTIFY_INTERNAL;
/** @brief Emit a nameless event only to the given inode's watches.
 * @param path Borrowed retained inode path, or NULL.
 * @param mask Linux event bits to deliver.
 * Execution writer keeps the provider and path live; no reference is retained.
 */
void vfs_notify_inode(const struct path *path,uint32_t mask) VFS_NOTIFY_INTERNAL;
/** @brief Emit a named event to a directory's watches.
 * @param parent Borrowed retained parent path, or NULL.
 * @param mask Linux child event bits.
 * @param cookie Rename cookie or zero.
 * @param name Borrowed optional basename, copied during delivery.
 * @param directory True if the child is a directory.
 * Execution writer is required; input paths and names remain caller-owned.
 */
void vfs_notify_child(const struct path *parent,uint32_t mask,uint32_t cookie,
                      const char *name,bool directory) VFS_NOTIFY_INTERNAL;
/** @brief Emit committed rename events while old and new names remain available.
 * @param source Borrowed retained source with its old name.
 * @param parent Borrowed retained destination parent.
 * @param name Borrowed destination basename, copied during delivery.
 * @param target Borrowed replaced target, possibly empty.
 * Execution writer keeps paths and provider live; no reference is retained.
 */
void vfs_notify_rename(const struct path *source,const struct path *parent,
                       const char *name,const struct path *target) VFS_NOTIFY_INTERNAL;
#undef VFS_NOTIFY_INTERNAL

struct vfs_rename {
    struct path source,parent,target;
    char *name;
    bool same;
    bool exchange;
};
/* All helpers require the caller's execution transaction. No internal spinlock
 * or backend callback is hidden behind a mount graph lock. */
/** @brief Resolve a child for a retained walker, preserving its private
 * pre-I/O native-workspace marker. The walker owns final normalization.
 */
int vfs_path_lookup_child_for_walk(const struct path *parent,const char *name,
                                   bool cached_only,struct path *out);
/** @brief Recognize an immediate-commit control by retained provider/key.
 * @param path Borrowed valid inode path, protected by execution ownership.
 * @return True only when its live provider promises immediate commit. */
bool vfs_pseudo_immediate_control(const struct path *path) __attribute__((weak));
bool vfs_path_covered(const struct mnt_namespace *ns,const struct path *path);
void vfs_follow_mounts(const struct mnt_namespace *ns,struct path *path);
/* Bind metadata returned by a completed native creation without re-looking up
 * the now-published name. Retain/publish one actual child identity. */
int vfs_bind_child(const struct path *parent,const char *name,
                       const struct storage_node *value,struct path *out);
void vfs_dentry_put(struct mount *mount,struct dentry *dentry);
/* Generation-guarded borrowed metadata, never cached authorization. Get returns
 * 1 for a positive result, -ENOENT for a negative hit, or 0 for a miss. */
int vfs_lookup_cache_get(const struct path *parent,const char *name,uint64_t generation,
                          struct storage_node *out);
void vfs_lookup_cache_store(const struct path *parent,const char *name,uint64_t generation,
                             const struct storage_node *node);
void vfs_lookup_cache_purge(struct mount *mount);
void vfs_path_parent(const struct path *root,struct path *path);
/* Initialize common type/size/identity fields before provider-specific stat. */
int vfs_stat_basic(const struct storage_node *node,struct kstat *out);
#endif
