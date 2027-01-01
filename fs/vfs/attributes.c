/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <linux/mount.h>

/** @copydoc vfs_path_access */
int vfs_path_access(const struct vfs_path *path,const struct task *task,uint32_t access)
{
    if (!vfs_path_valid(path)) return -EINVAL;
    const struct vfs_backend_ops *ops = path->mount->ops;
    return ops->access ? ops->access(path->mount->context, path, task, access) : -EOPNOTSUPP;
}

/** @copydoc vfs_path_getxattr */
int vfs_path_getxattr(const struct vfs_path *path,const char *name,void *value,
                      uint32_t capacity,uint32_t *length)
{
    if (!vfs_path_valid(path) || !name || !length || (capacity && !value)) return -EINVAL;
    const struct vfs_mount *mount=path->mount;
    if (!mount->ops->getxattr) return -EOPNOTSUPP;
    return mount->ops->getxattr(mount->context,&path->dentry->node,name,value,capacity,length);
}

int vfs_stat_basic(const struct storage_node *node,struct linux_stat_abi *out)
{
    if(node->size>INT64_MAX)return -EOVERFLOW;
    uint32_t type=node->type==RELIEFOS_FS_TYPE_DIR ? LINUX_S_IFDIR :
        node->type==RELIEFOS_FS_TYPE_SYMLINK ? LINUX_S_IFLNK :
        node->type==RELIEFOS_FS_TYPE_SOCKET ? LINUX_S_IFSOCK :
        node->type==RELIEFOS_FS_TYPE_FIFO ? LINUX_S_IFIFO :
        node->type==RELIEFOS_FS_TYPE_DEVICE ? node->flags&STORAGE_NODE_FLAG_DEV_BLOCK ? LINUX_S_IFBLK : LINUX_S_IFCHR : LINUX_S_IFREG;
    *out=(struct linux_stat_abi){.st_mode=type,.st_nlink=1,.st_size=(int64_t)node->size,
        .st_blksize=4096,.st_blocks=(int64_t)((node->size+511)/512),
        .st_ino=node->inode_generation ? node->inode_generation : node->entry_id ? node->entry_id : node->first_cluster ? node->first_cluster : 1};
    return 0;
}

int vfs_path_stat(const struct vfs_path *path,struct linux_stat_abi *out)
{
    if(!out)return -EINVAL;*out=(struct linux_stat_abi){0};
    if(!vfs_path_valid(path))return -EINVAL;
    struct linux_stat_abi value;int rc;
    if(path->mount->ops->getattr)rc=path->mount->ops->getattr(path->mount->context,path,&value);
    else {
        struct reliefos_permissions mode;
        rc=vfs_stat_basic(&path->dentry->node,&value);
        if(!rc)rc=vfs_path_permissions(path,&mode,false);
        if(!rc){value.st_mode|=mode.mode&07777;value.st_uid=mode.uid;value.st_gid=mode.gid;}
    }
    if(!rc)*out=value;return rc;
}

/** @brief Combine filesystem capacity with flags of this exact attachment.
 * @param path Borrowed retained path, required; provider remains pinned.
 * @param out Required native statfs destination, cleared on failure.
 * @return Zero or negative validation/provider errno. f_flags is calculated
 * from actual mount/SB policy, never inherited from another attachment through
 * a backend statfs result. Execution ownership required; no graph/module lock
 * spans the capacity callback. No allocation or ownership transfer here.
 */
int vfs_path_statfs(const struct vfs_path *path,struct linux_statfs_abi *out)
{
    if(!out)return -EINVAL;*out=(struct linux_statfs_abi){0};
    if(!vfs_path_valid(path))return -EINVAL;
    if(!path->mount->ops->statfs)return -EOPNOTSUPP;
    struct linux_statfs_abi value;int rc=path->mount->ops->statfs(path->mount->context,&path->dentry->node,&value);
    if(!rc) {
        uint64_t flags=vfs_path_mount_flags(path);
        value.f_flags=LINUX_ST_VALID|(flags&(MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_SYNCHRONOUS|MS_MANDLOCK|MS_NOATIME|MS_NODIRATIME));
        if(flags&MS_RELATIME)value.f_flags|=LINUX_ST_RELATIME;
        *out=value;
    }
    return rc;
}

/** @brief Enforce common positional write policy for path or captured I/O.
 * @param path Borrowed actual inode; equals the capture path when provided.
 * @param file Optional borrowed private open state, already write-authorized.
 * @param offset Byte position. @param bytes Kernel source, nullable at zero length.
 * @param length Byte count. @param written Actual count, cleared on failure before I/O.
 * @return Provider status or negative validation/mount errno.
 */
static int vfs_write_path(const struct vfs_path *path,struct vfs_open_file *file,uint64_t offset,
                          const void *bytes,uint32_t length,uint32_t *written)
{
    if(!written)return -EINVAL;*written=0;
    if(!vfs_path_valid(path) || (length && !bytes))return -EINVAL;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EISDIR;
    if(vfs_path_mount_flags(path)&MS_RDONLY)return -EROFS;
    const struct vfs_backend_ops *ops=path->mount->ops;
    char empty;int rc;
    if(file && ops->file_write)
        rc=ops->file_write(path->mount->context,&path->dentry->node,file->state,offset,
                           bytes ? bytes : &empty,length,written);
    else if(ops->write)
        rc=ops->write(path->mount->context,&path->dentry->node,offset,
                      bytes ? bytes : &empty,length,written);
    else return -EOPNOTSUPP;
    if(*written>length){*written=0;return -EIO;}
    if(*written && vfs_notify_event)vfs_notify_event(path,IN_MODIFY);
    return rc;
}

/** @copydoc vfs_path_write */
int vfs_path_write(const struct vfs_path *path,uint64_t offset,const void *bytes,
                    uint32_t length,uint32_t *written)
{return vfs_write_path(path,NULL,offset,bytes,length,written);}

/** @copydoc vfs_file_write */
int vfs_file_write(struct vfs_open_file *file,uint64_t offset,const void *bytes,
                   uint32_t length,uint32_t *written)
{return vfs_write_path(file ? &file->path : NULL,file,offset,bytes,length,written);}

int vfs_path_truncate(const struct vfs_path *path,uint64_t length)
{
    if(!vfs_path_valid(path))return -EINVAL;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EISDIR;
    if(path->dentry->node.type!=RELIEFOS_FS_TYPE_FILE)return -EINVAL;
    if(vfs_path_mount_flags(path)&MS_RDONLY)return -EROFS;
    int rc=path->mount->ops->truncate ?
        path->mount->ops->truncate(path->mount->context,&path->dentry->node,length) : -EOPNOTSUPP;
    if(!rc && vfs_notify_event)vfs_notify_event(path,IN_MODIFY);
    return rc;
}

int vfs_path_fallocate(const struct vfs_path *path,uint32_t mode,uint64_t offset,uint64_t length)
{
    if(!vfs_path_valid(path) || !length)return -EINVAL;
    if(offset>INT64_MAX || length>(uint64_t)INT64_MAX-offset)return -EFBIG;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EISDIR;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_FIFO)return -ESPIPE;
    if(path->dentry->node.type!=RELIEFOS_FS_TYPE_FILE)return -ENODEV;
    if(vfs_path_mount_flags(path)&MS_RDONLY)return -EROFS;
    int rc=path->mount->ops->fallocate ? path->mount->ops->fallocate(path->mount->context,
        &path->dentry->node,mode,offset,length) : -EOPNOTSUPP;
    if(!rc && vfs_notify_event)vfs_notify_event(path,IN_MODIFY);
    return rc;
}

int vfs_path_sync(const struct vfs_path *path,bool filesystem,bool data_only)
{
    if(!vfs_path_valid(path))return -EINVAL;
    return path->mount->ops->sync ? path->mount->ops->sync(path->mount->context,
        &path->dentry->node,filesystem,data_only) : filesystem ? 0 : -EINVAL;
}

/** @brief Complete a successful synchronous write through its retained inode.
 * @param path Required borrowed file path whose provider accepted the data.
 * @param data_only True for data-only synchronization.
 * @return Zero or the normal sync error. An immediate-commit generated control
 * has no deferred data to flush after its successful write. Explicit
 * fsync remains vfs_path_sync. Execution-owned, no graph lock across I/O. */
int vfs_path_sync_after_write(const struct vfs_path *path, bool data_only)
{
    if (!vfs_path_valid(path)) return -EINVAL;
    if (vfs_pseudo_immediate_control && vfs_pseudo_immediate_control(path)) return 0;
    return vfs_path_sync(path, false, data_only);
}

int vfs_namespace_sync(struct vfs_namespace *ns)
{
    if(!ns || !ns->root)return -EINVAL;
    int error=0;
    for(struct vfs_mount *mount=ns->mounts;mount;mount=mount->next) {
        struct vfs_path root={mount,mount->root},held={0};vfs_path_get(&root,&held);
        int rc=vfs_path_sync(&held,true,false);
        vfs_path_put(&held);
        if(rc==-EAGAIN)return rc;
        if(rc && !error)error=rc;
    }
    return error;
}

int vfs_path_utimens(const struct vfs_path *path,const struct linux_timespec *atime,
                     const struct linux_timespec *mtime)
{
    if(!vfs_path_valid(path))return -EINVAL;
    if(!atime && !mtime)return 0;
    if(vfs_path_mount_flags(path)&MS_RDONLY)return -EROFS;
    int rc=path->mount->ops->utimens ?
        path->mount->ops->utimens(path->mount->context,&path->dentry->node,atime,mtime) : -EOPNOTSUPP;
    if(!rc && vfs_notify_event) {
        uint32_t event=atime && mtime ? IN_ATTRIB : atime ? IN_ACCESS : IN_MODIFY;
        vfs_notify_event(path,event);
    }
    return rc;
}

int vfs_path_readlink(const struct vfs_path *path,char *buffer,size_t capacity,size_t *length)
{
    if(!length)return -EINVAL;*length=0;
    if(!vfs_path_valid(path) || !buffer || !capacity)return -EINVAL;
    if(path->dentry->node.type!=RELIEFOS_FS_TYPE_SYMLINK || !path->mount->ops->readlink)return -EINVAL;
    int rc=path->mount->ops->readlink(path->mount->context,&path->dentry->node,buffer,capacity,length);
    if(*length>capacity){*length=0;return -EIO;}
    return rc;
}
