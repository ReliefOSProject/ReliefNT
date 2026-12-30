/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <linux/mount.h>

/** @copydoc vfs_path_setxattr */
int vfs_path_setxattr(const struct path *path,const char *name,const void *value,
                      uint32_t length,uint32_t flags,bool remove)
{
    if (!vfs_path_valid(path) || !name || (length && !value)) return -EINVAL;
    if (vfs_path_mount_flags(path)&MS_RDONLY) return -EROFS;
    const struct mount *mount=real_mount(path->mnt);
    if (!mount->ops->setxattr) return -EOPNOTSUPP;
    int rc=mount->ops->setxattr(mount->context,&path->dentry->node,name,value,length,flags,remove);
    if (!rc && vfs_notify_event) vfs_notify_event(path,IN_ATTRIB);
    return rc;
}

int vfs_path_listxattr(const struct path *path,void *names,uint32_t capacity,
                       uint32_t *length,bool include_trusted)
{
    if (!vfs_path_valid(path) || !length || (capacity && !names)) return -EINVAL;
    const struct mount *mount=real_mount(path->mnt);
    if (!mount->ops->listxattr) return -EOPNOTSUPP;
    return mount->ops->listxattr(mount->context,&path->dentry->node,names,capacity,length,include_trusted);
}

/** @copydoc vfs_path_set_acl */
int vfs_path_set_acl(const struct path *path,const char *name,const void *value,
                     uint32_t length,bool clear_setgid)
{
    if (!vfs_path_valid(path) || !name || (length && !value)) return -EINVAL;
    if (vfs_path_mount_flags(path)&MS_RDONLY) return -EROFS;
    const struct mount *mount=real_mount(path->mnt);
    if (!mount->ops->set_acl) return -EOPNOTSUPP;
    int rc=mount->ops->set_acl(mount->context,&path->dentry->node,name,value,length,clear_setgid);
    if (!rc && vfs_notify_event) vfs_notify_event(path,IN_ATTRIB);
    return rc;
}
