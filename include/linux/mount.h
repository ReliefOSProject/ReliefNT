/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_MOUNT_H
#define _LINUX_MOUNT_H
#include <uapi/linux/mount.h>
#include <linux/path.h>
#include <linux/mnt_idmapping.h>

#define MNT_NOSUID      (1U << 0)
#define MNT_NODEV       (1U << 1)
#define MNT_NOEXEC      (1U << 2)
#define MNT_NOATIME     (1U << 3)
#define MNT_NODIRATIME  (1U << 4)
#define MNT_RELATIME    (1U << 5)
#define MNT_READONLY    (1U << 6)
#define MNT_NOSYMFOLLOW (1U << 7)
#define MNT_SHRINKABLE  (1U << 8)
#define MNT_WRITE_HOLD  (1U << 9)
#define MNT_SHARED      (1U << 12)
#define MNT_UNBINDABLE  (1U << 13)
#define MNT_INTERNAL    (1U << 14)
#define MNT_LOCK_ATIME  (1U << 18)
#define MNT_LOCK_NOEXEC (1U << 19)
#define MNT_LOCK_NOSUID (1U << 20)
#define MNT_LOCK_NODEV  (1U << 21)
#define MNT_LOCK_READONLY (1U << 22)
#define MNT_LOCKED      (1U << 23)
#define MNT_DOOMED      (1U << 24)
#define MNT_SYNC_UMOUNT (1U << 25)
#define MNT_MARKED      (1U << 26)
#define MNT_UMOUNT      (1U << 27)
#define MNT_ONRB        (1U << 28)
#define MNT_SHARED_MASK MNT_UNBINDABLE
#define MNT_ATIME_MASK (MNT_NOATIME | MNT_NODIRATIME | MNT_RELATIME)
#define MNT_USER_SETTABLE_MASK (MNT_NOSUID | MNT_NODEV | MNT_NOEXEC | MNT_ATIME_MASK | MNT_READONLY | MNT_NOSYMFOLLOW)
#define MNT_INTERNAL_FLAGS (MNT_SHARED | MNT_WRITE_HOLD | MNT_INTERNAL | MNT_DOOMED | MNT_SYNC_UMOUNT | MNT_MARKED | MNT_ONRB)

struct file;
struct mnt_namespace;
struct vfsmount {
    struct dentry *mnt_root;
    struct super_block *mnt_sb;
    int mnt_flags;
    struct mnt_idmap *mnt_idmap;
};

static inline struct mnt_idmap *mnt_idmap(const struct vfsmount *mnt) { return mnt->mnt_idmap; }
struct vfsmount *mntget(struct vfsmount *mnt);
void mntput(struct vfsmount *mnt);
/** @brief Release a still-detached anonymous mount tree on final file close. */
void dissolve_on_fput(struct vfsmount *mnt);
/** @brief Open an independent, unattached bind copy of a path. */
struct file *open_detached_copy(const struct path *path, bool recursive);
int mnt_want_write(struct vfsmount *mnt);
void mnt_drop_write(struct vfsmount *mnt);
bool mnt_is_readonly(struct vfsmount *mnt);
/** @brief Enumerate or describe mount attachments in the caller's reachable tree. */
long sys_statmount(const struct mnt_id_req __user *req, struct statmount __user *buf,
                   size_t size, unsigned int flags);
long sys_listmount(const struct mnt_id_req __user *req, u64 __user *ids,
                   size_t count, unsigned int flags);
#endif
