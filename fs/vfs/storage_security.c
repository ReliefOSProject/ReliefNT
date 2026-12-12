/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include "storage_backend.h"
#include "../../block/core/storage_internal.h"

int storage_backend_permissions(void *context, const struct vfs_path *path,
                                struct reliefos_permissions *value, bool write)
{
    struct storage_volume *volume = context;
    if (!vfs_path_valid(path) || !value || !volume ||
        path->dentry->node.volume_id != volume->volume_id) return -EINVAL;
    const struct storage_node *node = &path->dentry->node;
    if (node->flags & (STORAGE_NODE_FLAG_TMPFS | STORAGE_NODE_FLAG_EXT2 | STORAGE_NODE_FLAG_SQUASHFS))
        return storage_inode_permissions(node, value, write);
    if (volume->filesystem == STORAGE_FILESYSTEM_ISO9660) {
        if (write) return -EROFS;
        *value = (struct reliefos_permissions){0555, 0, 0};
        return 0;
    }
    if (!(node->flags & (STORAGE_NODE_FLAG_FAT32 | STORAGE_NODE_FLAG_EXFAT))) return -EOPNOTSUPP;

    struct storage_node current = *node;
    int rc = storage_inode_refresh(&current);
    if (rc) return rc;
    const struct fat_mount_options *options = &volume->fat_options;
    uint32_t mask = current.type == RELIEFOS_FS_TYPE_DIR ? options->dmask : options->fmask;
    struct reliefos_permissions effective = {0777u & ~mask, options->uid, options->gid};
    if (current.type == RELIEFOS_FS_TYPE_FILE && (current.flags & STORAGE_NODE_FLAG_DOS_READONLY))
        effective.mode &= ~0222u;
    if (write && (value->uid != effective.uid || value->gid != effective.gid ||
                  (value->mode & 07777u) != effective.mode)) return -EPERM;
    *value = effective;
    return 0;
}
