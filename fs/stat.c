/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/stat.h>
#include <linux/uaccess.h>
#include <reliefnt/mount.h>
#include <asm/stat.h>
#include "mount.h"

int vfs_getattr_nosec(const struct path *path, struct kstat *stat, u32 request_mask,
                      unsigned int query_flags)
{
    (void)request_mask;
    (void)query_flags;
    int rc = vfs_path_stat(path, stat);
    if (!rc) stat->result_mask |= STATX_BASIC_STATS;
    return rc;
}
EXPORT_SYMBOL(vfs_getattr_nosec);

int vfs_getattr(const struct path *path, struct kstat *stat, u32 request_mask,
                unsigned int query_flags)
{
    return vfs_getattr_nosec(path, stat, request_mask, query_flags);
}
EXPORT_SYMBOL(vfs_getattr);

void statx_mnt(const struct path *path, struct kstat *stat, u32 request_mask)
{
    struct mount *mount = real_mount(path->mnt);
    if (request_mask & STATX_MNT_ID_UNIQUE) {
        stat->mnt_id = mount->mnt_id_unique;
        stat->result_mask |= STATX_MNT_ID_UNIQUE;
    } else {
        stat->mnt_id = mount->mnt_id;
        stat->result_mask |= STATX_MNT_ID;
    }
    stat->attributes_mask |= STATX_ATTR_MOUNT_ROOT;
    if (path->dentry == path->mnt->mnt_root) stat->attributes |= STATX_ATTR_MOUNT_ROOT;
}

/* All fs providers return kernel IDs, native dev_t and timespec64. Only the
 * copyout boundary translates them into the caller's user namespace and ABI. */
int cp_new_stat(const struct kstat *st, struct stat __user *out)
{
    struct user_namespace *ns = current_user_ns();
    struct stat result = {
        .st_dev = new_encode_dev(st->dev), .st_rdev = new_encode_dev(st->rdev),
        .st_ino = st->ino, .st_mode = st->mode, .st_nlink = st->nlink,
        .st_uid = from_kuid_munged(ns, st->uid), .st_gid = from_kgid_munged(ns, st->gid),
        .st_size = st->size, .st_blksize = st->blksize, .st_blocks = st->blocks,
        .st_atime = st->atime.tv_sec, .st_atime_nsec = st->atime.tv_nsec,
        .st_mtime = st->mtime.tv_sec, .st_mtime_nsec = st->mtime.tv_nsec,
        .st_ctime = st->ctime.tv_sec, .st_ctime_nsec = st->ctime.tv_nsec,
    };
    return copy_to_user(out, &result, sizeof(result)) ? -EFAULT : 0;
}

static struct statx_timestamp statx_time(struct timespec64 t)
{
    return (struct statx_timestamp){ .tv_sec = t.tv_sec, .tv_nsec = t.tv_nsec };
}

int cp_statx(const struct kstat *st, struct statx __user *out)
{
    struct user_namespace *ns = current_user_ns();
    struct statx result = {
        .stx_mask = (st->result_mask | STATX_BASIC_STATS) & ~STATX_CHANGE_COOKIE,
        .stx_attributes = st->attributes, .stx_attributes_mask = st->attributes_mask,
        .stx_dev_major = MAJOR(st->dev), .stx_dev_minor = MINOR(st->dev),
        .stx_rdev_major = MAJOR(st->rdev), .stx_rdev_minor = MINOR(st->rdev),
        .stx_mode = st->mode, .stx_nlink = st->nlink, .stx_ino = st->ino,
        .stx_uid = from_kuid_munged(ns, st->uid), .stx_gid = from_kgid_munged(ns, st->gid),
        .stx_size = st->size, .stx_blksize = st->blksize, .stx_blocks = st->blocks,
        .stx_atime = statx_time(st->atime), .stx_mtime = statx_time(st->mtime),
        .stx_ctime = statx_time(st->ctime), .stx_btime = statx_time(st->btime),
        .stx_mnt_id = st->mnt_id, .stx_dio_mem_align = st->dio_mem_align,
        .stx_dio_offset_align = st->dio_offset_align, .stx_subvol = st->subvol,
        .stx_atomic_write_unit_min = st->atomic_write_unit_min,
        .stx_atomic_write_unit_max = st->atomic_write_unit_max,
        .stx_atomic_write_segments_max = st->atomic_write_segments_max,
    };
    return copy_to_user(out, &result, sizeof(result)) ? -EFAULT : 0;
}
