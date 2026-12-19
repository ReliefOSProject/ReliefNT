/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"

/** @copydoc vfs_path_next_ancestor */
bool vfs_path_next_ancestor(const struct vfs_path *path, struct vfs_path *parent)
{
    if (!vfs_path_valid(path) || !parent) return false;
    if (path->dentry == path->mount->root) {
        if (!path->mount->point.mount) return false;
        *parent = path->mount->point;
    } else {
        if (!path->dentry->parent) return false;
        *parent = (struct vfs_path){path->mount, path->dentry->parent};
    }
    return true;
}

struct vfs_namespace *vfs_path_namespace(const struct vfs_path *path)
{return vfs_path_valid(path) ? path->mount->ns : NULL;}

const char *vfs_path_name(const struct vfs_path *path)
{return vfs_path_valid(path) ? path->dentry->name : NULL;}

bool vfs_path_same_inode(const struct vfs_path *left,const struct vfs_path *right)
{
    return vfs_path_valid(left) && vfs_path_valid(right) && left->mount->ops==right->mount->ops &&
        left->mount->context==right->mount->context &&
        left->mount->ops->same_node(left->mount->context,&left->dentry->node,&right->dentry->node);
}

bool vfs_path_same_filesystem(const struct vfs_path *left,const struct vfs_path *right)
{
    return vfs_path_valid(left) && vfs_path_valid(right) &&
        left->mount->ops==right->mount->ops && left->mount->context==right->mount->context;
}

/** @brief Read an actual inode with its current attachment access policy.
 * @param path Borrowed retained regular path, required.
 * @param offset Byte position. @param buffer Destination, NULL only at capacity0.
 * @param capacity Available bytes. @param read Required actual count output.
 * @return Provider status or negative input/type/unsupported/count errno.
 * Execution ownership required; provider remains pinned, no graph/module lock
 * spans I/O. No allocation or ownership change; policy is passed per access.
 */
int vfs_path_read(const struct vfs_path *path,uint64_t offset,void *buffer,
                    uint32_t capacity,uint32_t *read)
{
    if(!read)return -EINVAL;
    *read=0;
    if(!vfs_path_valid(path) || (capacity && !buffer))return -EINVAL;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EISDIR;
    if(!path->mount->ops->read)return -EOPNOTSUPP;
    char empty;
    if(!buffer)buffer=&empty;
    int rc=path->mount->ops->read(path->mount->context,&path->dentry->node,offset,buffer,capacity,read,vfs_path_mount_flags(path));
    if(*read>capacity){*read=0;return -EIO;}
    return rc;
}

/** @brief Read through an optional OFD cursor with current attachment policy.
 * @param path Borrowed retained regular path, required.
 * @param offset Byte position. @param buffer Destination, NULL at capacity0.
 * @param capacity Available bytes. @param read Required actual count output.
 * @param cursor Borrowed optional cursor; invalidated on fallback/count error.
 * @return Provider status or negative validation/type/unsupported/count errno.
 * Execution ownership required; no graph/module lock spans I/O, no allocation
 * or ownership change. A cursor never substitutes for the actual inode/policy.
 */
int vfs_path_read_cursor(const struct vfs_path *path,uint64_t offset,void *buffer,
                            uint32_t capacity,uint32_t *read,struct storage_read_cursor *cursor)
{
    if(!read)return -EINVAL;*read=0;
    if(!vfs_path_valid(path) || (capacity && !buffer))return -EINVAL;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EISDIR;
    if(!cursor || !path->mount->ops->read_cursor) {
        if(cursor)cursor->valid=0;
        return vfs_path_read(path,offset,buffer,capacity,read);
    }
    char empty;
    int rc=path->mount->ops->read_cursor(path->mount->context,&path->dentry->node,offset,
        buffer ? buffer : &empty,capacity,read,cursor,vfs_path_mount_flags(path));
    if(*read>capacity){cursor->valid=0;*read=0;return -EIO;}
    return rc;
}

/** @brief Enumerate an actual directory with its selected attachment policy.
 * @param path Borrowed retained directory path, required.
 * @param cursor Required provider-owned opaque cursor value.
 * @param entry Required entry output.
 * @return One entry, zero EOF or negative validation/type/unsupported/provider
 * errno. Execution ownership required; provider stays pinned, no graph/module
 * lock spans I/O. No allocation or ownership transfer by this adapter.
 */
int vfs_path_readdir(const struct vfs_path *path,uint64_t *cursor,struct reliefos_dir_entry *entry)
{
    if(!vfs_path_valid(path) || !cursor || !entry)return -EINVAL;
    if(path->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(!path->mount->ops->readdir)return -EOPNOTSUPP;
    return path->mount->ops->readdir(path->mount->context,&path->dentry->node,cursor,entry,vfs_path_mount_flags(path));
}

/* Linux needs only the name here. The caller obtains the inode and type
 * through the retained directory with vfs_path_dirent_stat. */
int vfs_path_readdir_name(const struct vfs_path *path,uint64_t *cursor,char name[VFS_NAME_MAX+1])
{
    if (!vfs_path_valid(path) || !cursor || !name) return -EINVAL;
    if (path->dentry->node.type!=RELIEFOS_FS_TYPE_DIR) return -ENOTDIR;
    const struct vfs_mount *mount=path->mount;
    if (mount->ops->readdir_name)
        return mount->ops->readdir_name(mount->context,&path->dentry->node,cursor,name,
                                        VFS_NAME_MAX+1,vfs_path_mount_flags(path));
    struct reliefos_dir_entry legacy={0};
    int rc=vfs_path_readdir(path,cursor,&legacy);
    if (rc>0) {
        size_t length=0;
        while (length<sizeof(legacy.name) && legacy.name[length]) ++length;
        if (length==sizeof(legacy.name)) return -EIO;
        __builtin_memcpy(name,legacy.name,length+1);
    }
    return rc;
}

int vfs_path_permissions(const struct vfs_path *path,struct reliefos_permissions *value,bool write)
{
    if(!vfs_path_valid(path) || !value)return -EINVAL;
    if(!path->mount->ops->permissions)return -EOPNOTSUPP;
    int rc=path->mount->ops->permissions(path->mount->context,path,value,write);
    if(!rc && write && vfs_notify_event)vfs_notify_event(path,IN_ATTRIB);
    return rc;
}

/** @brief Read attachment policy combined with current shared backing flags.
 * @param path Borrowed retained path, nullable; execution ownership required.
 * @return Supported MS bits or zero for invalid input. Readonly from either
 * owner remains effective. Pure query; no allocation/I/O/ownership transfer.
 */
uint64_t vfs_path_mount_flags(const struct vfs_path *path)
{
    return vfs_path_valid(path) ? path->mount->policy|vfs_super_flags(path->mount) : 0;
}

/** @brief Configure a detached attachment without mutating its shared backend.
 * @param mount Owned mount never exposed or published in a namespace.
 * @param flags Only per-mount bits and optional strictatime selector.
 * @return Zero or negative state/unsupported errno, preserving state on error.
 * A lazily detached attachment keeps its policy until retirement.
 * Inherited policy-lock changes return EPERM before publication.
 * Pure execution-owned publication, no callbacks/allocation/ownership change.
 */
int vfs_mount_set_flags(struct vfs_mount *mount,uint64_t flags)
{
    if(!mount || !mount->references)return -EINVAL;
    if(mount->ns || mount->point.mount || mount->lazy_detached || mount->exposed_detached)return -EBUSY;
    if(flags&~(VFS_MOUNT_POLICY_MASK|MS_STRICTATIME))return -EOPNOTSUPP;
    uint64_t policy=vfs_policy_bits(flags);
    if((policy^mount->policy)&mount->locked_policy)return -EPERM;
    mount->policy=policy;return 0;
}

/** @brief Change only the exact attached root's policy for MS_BIND|MS_REMOUNT.
 * @param path Borrowed retained mount root, not an interior dentry.
 * @param flags Remount flags without MS_BIND and MS_REMOUNT. Supported shared
 * policy bits and MS_REC are ignored; no submount or superblock is changed.
 * @return Zero, EINVAL for a non-mount root, EOPNOTSUPP for unsupported flags,
 * or EBUSY for a readonly transition with local writers. Validation and
 * policy publication are serialized by execution ownership, with no backend
 * reconfiguration. Omitted atime flags preserve the attachment's selection.
 * Inherited restriction or atime-lock changes return EPERM before mutation.
 */
int vfs_path_bind_remount(const struct vfs_path *path,uint64_t flags)
{
    if(!vfs_path_valid(path) || !path->mount->ns || path->dentry!=path->mount->root)return -EINVAL;
    if(flags&~(VFS_MOUNT_POLICY_MASK|VFS_SUPER_POLICY_MASK|MS_STRICTATIME|MS_REC))return -EOPNOTSUPP;
    struct vfs_mount *mount=path->mount;
    const uint64_t atime=MS_NOATIME|MS_NODIRATIME|MS_RELATIME;
    if(!(flags&(atime|MS_STRICTATIME)))flags|=mount->policy&atime;
    else if(flags&MS_NOATIME)flags&=~MS_RELATIME;
    else flags|=MS_RELATIME;
    uint64_t policy=vfs_policy_bits(flags);
    if((policy^mount->policy)&mount->locked_policy)return -EPERM;
    if(mount->writers && (policy&MS_RDONLY) && !(vfs_path_mount_flags(path)&MS_RDONLY))return -EBUSY;
    mount->policy=policy;
    vfs_namespace_changed(mount->ns);
    return 0;
}

/** @brief Reconfigure the selected attachment after shared backend preparation.
 * @param path Borrowed attached or exposed unpublished filesystem root.
 * @param flags Requested supported MS flags; omitted atime preserves old bits.
 * @param options Optional copied filesystem-specific configuration.
 * @return Zero or input/unsupported/readonly/backend errno. Failed preparation
 * leaves mount policy unchanged. Execution ownership required; no graph/module
 * lock spans the optional shared-policy callback. Strictatime clears noatime
 * and relatime. All other attachment policy changes affect this mount alone.
 * Inherited lock violations return EPERM before any backend callback.
 */
static int vfs_remount(const struct vfs_path *path,uint64_t flags,const char *options)
{
    if(!vfs_path_valid(path) || (!path->mount->ns && !path->mount->exposed_detached) ||
       path->dentry!=path->mount->root)return -EINVAL;
    if(flags&~(VFS_MOUNT_POLICY_MASK|VFS_SUPER_POLICY_MASK|MS_STRICTATIME))return -EOPNOTSUPP;
    struct vfs_mount *mount=path->mount;
    const uint64_t atime=MS_NOATIME|MS_NODIRATIME|MS_RELATIME;
    uint64_t policy=vfs_policy_bits(flags),shared=flags&VFS_SUPER_POLICY_MASK;
    if(!(flags&(atime|MS_STRICTATIME)))policy|=mount->policy&atime;
    if((policy^mount->policy)&mount->locked_policy)return -EPERM;
    int rc=0;
    if(mount->ops->remount_options)
        rc=mount->ops->remount_options(mount->context,shared,options);
    else if(options && options[0])rc=-EOPNOTSUPP;
    else if(mount->ops->remount)rc=mount->ops->remount(mount->context,shared);
    else if(shared!=vfs_super_flags(mount))rc=(vfs_super_flags(mount)&MS_RDONLY) && !(shared&MS_RDONLY) ? -EROFS : -EOPNOTSUPP;
    if(!rc) {
        mount->policy=policy;
        vfs_namespace_changed(mount->ns);
    }
    return rc;
}

/** @brief Remount an attached or exposed unpublished filesystem.
 * @param path Retained filesystem root. @param flags Requested Linux mount policy.
 * @return Zero or negative errno, preserving policy on failure.
 */
int vfs_path_remount(const struct vfs_path *path,uint64_t flags)
{
    return vfs_remount(path,flags,NULL);
}

/** @brief Reconfigure backend options and mount policy in one transaction.
 * @param path Retained attached or exposed unpublished filesystem root.
 * @param flags Requested Linux mount policy.
 * @param options Optional filesystem-specific data, validated by its backend.
 * @return Zero or negative errno, preserving options and policy on failure.
 * Execution ownership retains the provider and serializes validation/commit.
 */
int vfs_path_remount_options(const struct vfs_path *path,uint64_t flags,const char *options)
{
    return vfs_remount(path,flags,options);
}

int vfs_path_dirent_stat(const struct vfs_path *directory,const char *name,struct linux_stat_abi *out)
{
    if(!out)return -EINVAL;*out=(struct linux_stat_abi){0};
    if(!vfs_path_valid(directory) || !name || !name[0])return -EINVAL;
    if(directory->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    struct vfs_path child={0};int rc=0;
    if(!__builtin_strcmp(name,"."))vfs_path_get(directory,&child);
    else if(!__builtin_strcmp(name,"..")) {
        struct vfs_path parent={directory->mount,directory->dentry->parent ? directory->dentry->parent : directory->dentry};
        vfs_path_get(&parent,&child);
    } else rc=vfs_path_lookup_child(directory,name,&child);
    if(!rc)rc=vfs_path_stat(&child,out);
    vfs_path_put(&child);return rc;
}

int vfs_path_new_file(const struct vfs_path *parent,const char *name,
                         const struct reliefos_permissions *value,struct vfs_path *out)
{return !out ? -EINVAL : vfs_path_create_node(parent,name,LINUX_S_IFREG,value,NULL,out);}

/** @brief Create one member with the provider's ordinary or device callback.
 * @param parent Held directory and attachment. @param name Literal component.
 * @param type Linux inode type. @param value Final ownership and permissions.
 * @param target Symlink target, otherwise NULL. @param device Encoded rdev.
 * @param create_device Select device creation and validate its inode type.
 * @param umask Mask applied when there is no inherited ACL.
 * @param out Optional retained created path.
 * @return Zero or negative errno. Reserve publication state before mutation;
 * failures leave no dentry and provider pin failures roll back the inode.
 */
static int vfs_create_member(const struct vfs_path *parent,const char *name,uint32_t type,
                             const struct reliefos_permissions *value,const char *target,
                             uint32_t device,bool create_device,uint32_t umask,struct vfs_path *out)
{
    if(out)*out=(struct vfs_path){0};
    if(!vfs_path_valid(parent) || !name || !name[0] || !value ||
       !__builtin_strcmp(name,".") || !__builtin_strcmp(name,".."))return -EINVAL;
    size_t length=0;
    for(;name[length];++length) {
        if(name[length]=='/')return -EINVAL;
        if(length>=VFS_NAME_MAX)return -ENAMETOOLONG;
    }
    if(parent->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(parent->dentry->disconnected)return -ENOENT;
    bool special=type==LINUX_S_IFCHR || type==LINUX_S_IFBLK;
    if(create_device && !special)return -EINVAL;
    if(!create_device && special)return -EOPNOTSUPP;
    if(!special && type!=LINUX_S_IFREG && type!=LINUX_S_IFDIR && type!=LINUX_S_IFLNK &&
       type!=LINUX_S_IFIFO && type!=LINUX_S_IFSOCK)return -EOPNOTSUPP;
    if(type==LINUX_S_IFLNK && (!target || !target[0]))return -ENOENT;
    if(type!=LINUX_S_IFLNK && target)return -EINVAL;
    if(vfs_path_mount_flags(parent)&MS_RDONLY)return -EROFS;
    if(special && !parent->mount->ops->create_device)return -EOPNOTSUPP;
    if(!special && !parent->mount->ops->create_node)return -EROFS;
    struct vfs_dentry *reserved=NULL;
    if(out) {
        reserved=kernel_malloc(sizeof(*reserved));if(!reserved)return -ENOMEM;
        *reserved=(struct vfs_dentry){.parent=parent->dentry};
        reserved->name=kernel_malloc(length+1);
        if(!reserved->name){kernel_free(reserved);return -ENOMEM;}
        __builtin_memcpy(reserved->name,name,length+1);
    }
    struct storage_node node;void *pin=NULL;
    int rc=special ? parent->mount->ops->create_device(parent->mount->context,&parent->dentry->node,
                    name,type,value,device,umask,&node,reserved ? &pin : NULL) :
        parent->mount->ops->create_node(parent->mount->context,&parent->dentry->node,name,type,value,target,umask,&node,
                    reserved ? &pin : NULL);
    if(rc) {
        if(reserved){kernel_free(reserved->name);kernel_free(reserved);}
        return rc;
    }
    if(vfs_notify_child)vfs_notify_child(parent,IN_CREATE,0,name,type==LINUX_S_IFDIR);
    if(!out)return 0;
    reserved->node=node;reserved->backend_pin=pin;
    ++parent->dentry->references;
    reserved->next=parent->dentry->children;parent->dentry->children=reserved;
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(parent->mount,reserved);
    struct vfs_path created={parent->mount,reserved};vfs_path_get(&created,out);return 0;
}

/** @brief Create a non-device member through the retained parent.
 * @param parent Held directory and attachment. @param name Literal component.
 * @param type Linux inode type. @param value Authorized owner and permissions.
 * @param target Symlink target, otherwise NULL. @param out Optional retained path.
 * @return Zero or negative errno. Failure publishes no child.
 */
int vfs_path_create_node(const struct vfs_path *parent,const char *name,uint32_t type,
                         const struct reliefos_permissions *value,const char *target,struct vfs_path *out)
{
    return vfs_create_member(parent,name,type,value,target,0,false,0,out);
}

/** @brief Create a character or block member through the retained parent.
 * @param parent Held directory and attachment. @param name Literal component.
 * @param type Linux device inode type. @param value Authorized owner and permissions.
 * @param device Encoded Linux rdev. @param out Optional retained path.
 * @return Zero or negative errno. Failure publishes no child.
 */
int vfs_path_create_device(const struct vfs_path *parent,const char *name,uint32_t type,
                           const struct reliefos_permissions *value,uint32_t device,struct vfs_path *out)
{
    return vfs_create_member(parent,name,type,value,NULL,device,true,0,out);
}

/** @copydoc vfs_path_create_masked */
int vfs_path_create_masked(const struct vfs_path *parent,const char *name,uint32_t type,
                          const struct reliefos_permissions *value,const char *target,
                          uint32_t device,uint32_t umask,struct vfs_path *out)
{
    bool special=type==LINUX_S_IFCHR || type==LINUX_S_IFBLK;
    return vfs_create_member(parent,name,type,value,target,device,special,umask&0777u,out);
}

int vfs_path_create_tmpfile(const struct vfs_path *parent,const struct reliefos_permissions *value,
                               uint32_t umask,bool linkable,struct vfs_path *out)
{
    if(!out)return -EINVAL;*out=(struct vfs_path){0};
    if(!vfs_path_valid(parent) || !value)return -EINVAL;
    if(parent->dentry->disconnected)return -ENOENT;
    if(parent->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(vfs_path_mount_flags(parent)&MS_RDONLY)return -EROFS;
    if(!parent->mount->ops->create_tmpfile)return -EOPNOTSUPP;

    struct vfs_dentry *dentry=kernel_malloc(sizeof(*dentry));
    if(!dentry)return -ENOMEM;
    /* A disconnected diagnostic name is used by /proc/PID/fd readlink. */
    char *name=kernel_malloc(sizeof("#4294967295"));
    if(!name){kernel_free(dentry);return -ENOMEM;}
    *dentry=(struct vfs_dentry){.parent=parent->dentry,.disconnected=true,
        .tmpfile_linkable=linkable,.name=name};
    struct storage_node node={0};void *pin=NULL;
    int rc=parent->mount->ops->create_tmpfile(parent->mount->context,&parent->dentry->node,
                                               value,umask,&node,&pin);
    if(rc || !pin || node.type!=RELIEFOS_FS_TYPE_FILE) {
        if(pin)parent->mount->ops->release(parent->mount->context,&node,pin);
        kernel_free(name);
        kernel_free(dentry);
        return rc ? rc : -EIO;
    }
    char digits[10];
    unsigned count=0;
    uint32_t ino=node.first_cluster;
    do {
        digits[count++]=(char)('0'+ino%10);
        ino/=10;
    } while(ino);
    name[0]='#';
    for(unsigned i=0;i<count;++i)name[i+1]=digits[count-i-1];
    name[count+1]=0;
    dentry->node=node;dentry->backend_pin=pin;++parent->dentry->references;
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(parent->mount,dentry);
    struct vfs_path anonymous={parent->mount,dentry};vfs_path_get(&anonymous,out);
    return 0;
}
