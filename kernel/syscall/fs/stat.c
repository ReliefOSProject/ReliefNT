#include "../internal.h"
#include <reliefnt/devfs.h>

/** @brief Preserve the established fallback identity for pathless descriptions.
 * @param st Borrowed builtin type/size metadata, nullable for an empty file.
 * @return Nonzero stable63-bit fallback inode; no namespace lookup or lifetime
 * transfer. Real filesystem paths obtain their native inode through getattr.
 */
static uint64_t linux_stat_fallback_inode(const struct reliefos_stat *st)
{
    uint64_t hash=1469598103934665603ULL;
    if(st)hash^=st->size+((uint64_t)st->type<<32);
    hash&=0x7fffffffffffffffULL;return hash ? hash : 1;
}

/** @brief Apply the common generated-device identity policy after getattr.
 * @param out Actual stat result, required; native rdev fields are preserved.
 * @param node Borrowed held inode, nullable for pathless anonymous objects.
 * No allocation/path lookup/ownership transfer. Execution ownership required;
 * native driver/card registries remain stable through the pure query.
 */
static void linux_stat_device_identity(struct kstat *out,const struct storage_node *node)
{devfs_stat_identity(out,node);}

/** @brief Obtain metadata from a retained inode and encode device identities.
 * @param out Required Linux stat output, empty on provider failure.
 * @param path Borrowed inode path retaining its mount/provider during I/O.
 * @return Zero or negative errno. Never resolves a displayed name; the caller
 * performs directory-search authorization before obtaining this object and
 * holds execution ownership without graph/module spinlocks across callbacks.
 */
int linux_stat_from_path(struct kstat *out,const struct path *path)
{
    int rc = vfs_getattr(path, out, STATX_BASIC_STATS, 0);
    if(!rc && (vfs_path_node(path)->flags&STORAGE_NODE_FLAG_DEV_NODE))
        linux_stat_device_identity(out,vfs_path_node(path));
    return rc;
}

/** @brief Encode metadata for an admitted pathless node without name lookup.
 * @param out Required Linux stat result. @param st Borrowed type/size, nullable.
 * @param node Optional builtin or already-held anonymous backend identity.
 * @return Zero or negative inode/builtin-metadata errno. Builtin devices read
 * the same virtual inode metadata used by chmod/chown. Caller retains the descriptor/
 * inode/provider during I/O under execution ownership. No path replay, graph
 * lock or ownership transfer; real mounted paths use linux_stat_from_path.
 */
int linux_stat_from_node(struct kstat *out,const struct reliefos_stat *st,
                            const struct storage_node *node)
{
    if (node && (node->flags & (STORAGE_NODE_FLAG_EXT2 | STORAGE_NODE_FLAG_TMPFS))) return storage_inode_stat(node, out);
    uint32_t type = st ? st->type : RELIEFOS_FS_TYPE_FILE;
    uint32_t mode = type == RELIEFOS_FS_TYPE_DIR ? 0040755u :
                    type == RELIEFOS_FS_TYPE_FIFO ? S_IFIFO | 0666u :
                    type == RELIEFOS_FS_TYPE_SOCKET ? S_IFSOCK | 0777u :
                    type == RELIEFOS_FS_TYPE_SYMLINK ? 0120777u :
                    type == RELIEFOS_FS_TYPE_DEVICE ?
                        ((node && (node->flags & STORAGE_NODE_FLAG_DEV_BLOCK)) ? 0060660u : 0020660u) : 0100644u;
    *out = (struct kstat){0};
    out->dev = node && (node->flags & STORAGE_NODE_FLAG_SYSFS) ? STORAGE_SYSFS_DEVICE :
        node && (node->flags & STORAGE_NODE_FLAG_PROC) ? STORAGE_PROCFS_DEVICE :
        node && (node->flags & (STORAGE_NODE_FLAG_DEV_NODE | STORAGE_NODE_FLAG_DEV_DIR |
                               STORAGE_NODE_FLAG_DEV_LINK)) ? STORAGE_DEVFS_DEVICE :
        node ? new_decode_dev(storage_volume_device(node->volume_id)) : 1;
    out->ino = linux_stat_fallback_inode(st);
    out->nlink = 1;
    out->mode = mode;
    linux_stat_device_identity(out,node);
    out->size = st ? (int64_t)st->size : 0;
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
    if(node && (node->flags&(STORAGE_NODE_FLAG_DEV_NODE|
                            STORAGE_NODE_FLAG_DEV_DIR|STORAGE_NODE_FLAG_DEV_LINK))) {
        struct reliefos_permissions value;
        int rc=fs_virtual_permissions("builtin-device",node,&value,false);
        if(rc){*out=(struct kstat){0};return rc;}
        out->mode=(out->mode&S_IFMT)|(value.mode&07777);
        out->uid.val=value.uid;out->gid.val=value.gid;
    }
    return 0;
}

/** @brief Report private descriptor inode metadata, including sockfs mode and IDs. */
void linux_stat_fd_type(struct kstat *out, const struct task_file *file)
{
    if (file && file->kind == TASK_FILE_KIND_PIDFD) {
        *out = (struct kstat){.mode = 0700u, .ino = file->aux2,
            .nlink = 1, .blksize = 4096};
        return;
    }
    if (file && file->socket_ino) {
        out->mode = S_IFSOCK | file->socket_permissions.mode;
        out->ino = file->socket_ino;
        out->uid.val = file->socket_permissions.uid;
        out->gid.val = file->socket_permissions.gid;
        out->ctime.tv_sec = file->socket_ctime.tv_sec;
        out->ctime.tv_nsec = file->socket_ctime.tv_nsec;
        out->dev = 0;
        out->rdev = 0;
        out->nlink = 1;
        return;
    }
    if (file && task_file_is_anon(file)) {
        const struct inode *inode = file_inode(&file->filp);
        out->dev = inode->i_sb->s_dev;
        out->ino = inode->i_ino;
        out->mode = inode->i_mode;
        out->uid.val = __kuid_val(inode->i_uid);
        out->gid.val = __kgid_val(inode->i_gid);
        out->nlink = 1;
        out->rdev = 0;
        out->size = i_size_read(inode);
        out->blksize = inode->i_sb->s_blocksize;
        out->blocks = (out->size + 511) / 512;
        return;
    }
    /* The legacy SDK labels anonymous pipes as devices. Linux get_pipe_inode()
     * creates S_IFIFO | 0600; it must not look like a terminal to libc/sudo. */
    if (file && (file->flags & TASK_FILE_FLAG_PIPE) && !file->inode && !file->filp.f_path.mnt) {
        out->mode = S_IFIFO | 0600u;
        out->rdev = 0;
    }
}

/**
 * Stat for fd.
 * @param fd Value supplied by the caller.
 * @param task Value supplied by the caller.
 * @param st Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int stat_for_fd(int fd, struct task_struct *task, struct reliefos_stat *st)
{
    struct task_file *file;
    if (!st) {
        return -RELIEFOS_EFAULT;
    }
    file = task_file_for_fd(task, fd);
    if (file) {
        st->type = ((file->flags & TASK_FILE_FLAG_PIPE) != 0)
                       ? RELIEFOS_FS_TYPE_DEVICE
                                                         : file->node.type;
        st->reserved = 0;
        st->size = file->node.size;
        return 0;
    }
    return -RELIEFOS_EBADF;
}
