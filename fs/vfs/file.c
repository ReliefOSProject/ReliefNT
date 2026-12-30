/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include "../internal.h"

/** @copydoc vfs_path_next_ancestor */
bool vfs_path_next_ancestor(const struct path *path, struct path *parent)
{
    if (!vfs_path_valid(path) || !parent) return false;
    if (path->dentry == path->mnt->mnt_root) {
        if (!real_mount(real_mount(path->mnt)->point.mnt)) return false;
        *parent = real_mount(path->mnt)->point;
    } else {
        if (!path->dentry->parent) return false;
        *parent = (struct path){path->mnt, path->dentry->parent};
    }
    return true;
}

struct mnt_namespace *vfs_path_namespace(const struct path *path)
{return vfs_path_valid(path) ? real_mount(path->mnt)->mnt_ns : NULL;}

const char *vfs_path_name(const struct path *path)
{return vfs_path_valid(path) ? path->dentry->name : NULL;}

bool vfs_path_same_inode(const struct path *left,const struct path *right)
{
    return vfs_path_valid(left) && vfs_path_valid(right) && real_mount(left->mnt)->ops==real_mount(right->mnt)->ops &&
        real_mount(left->mnt)->context==real_mount(right->mnt)->context &&
        real_mount(left->mnt)->ops->same_node(real_mount(left->mnt)->context,&left->dentry->node,&right->dentry->node);
}

bool vfs_path_same_filesystem(const struct path *left,const struct path *right)
{
    return vfs_path_valid(left) && vfs_path_valid(right) &&
        real_mount(left->mnt)->ops==real_mount(right->mnt)->ops && real_mount(left->mnt)->context==real_mount(right->mnt)->context;
}

/** @brief Read an actual inode with its current attachment access policy.
 * @param path Borrowed retained regular path, required.
 * @param offset Byte position. @param buffer Destination, NULL only at capacity0.
 * @param capacity Available bytes. @param read Required actual count output.
 * @return Provider status or negative input/type/unsupported/count errno.
 * Execution ownership required; provider remains pinned, no graph/module lock
 * spans I/O. No allocation or ownership change; policy is passed per access.
 */
int vfs_path_read(const struct path *path,uint64_t offset,void *buffer,
                    uint32_t capacity,uint32_t *read)
{
    if(!read)return -EINVAL;
    *read=0;
    if(!vfs_path_valid(path) || (capacity && !buffer))return -EINVAL;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EISDIR;
    if(!real_mount(path->mnt)->ops->read)return -EOPNOTSUPP;
    char empty;
    if(!buffer)buffer=&empty;
    int rc=real_mount(path->mnt)->ops->read(real_mount(path->mnt)->context,&path->dentry->node,offset,buffer,capacity,read,vfs_path_mount_flags(path));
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
int vfs_path_read_cursor(const struct path *path,uint64_t offset,void *buffer,
                            uint32_t capacity,uint32_t *read,struct storage_read_cursor *cursor)
{
    if(!read)return -EINVAL;*read=0;
    if(!vfs_path_valid(path) || (capacity && !buffer))return -EINVAL;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EISDIR;
    if(!cursor || !real_mount(path->mnt)->ops->read_cursor) {
        if(cursor)cursor->valid=0;
        return vfs_path_read(path,offset,buffer,capacity,read);
    }
    char empty;
    int rc=real_mount(path->mnt)->ops->read_cursor(real_mount(path->mnt)->context,&path->dentry->node,offset,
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
int vfs_path_readdir(const struct path *path,uint64_t *cursor,struct reliefos_dir_entry *entry)
{
    if(!vfs_path_valid(path) || !cursor || !entry)return -EINVAL;
    if(path->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(!real_mount(path->mnt)->ops->readdir)return -EOPNOTSUPP;
    return real_mount(path->mnt)->ops->readdir(real_mount(path->mnt)->context,&path->dentry->node,cursor,entry,vfs_path_mount_flags(path));
}

/* Linux needs only the name here. The caller obtains the inode and type
 * through the retained directory with vfs_path_dirent_stat. */
int vfs_path_readdir_name(const struct path *path,uint64_t *cursor,char name[VFS_NAME_MAX+1])
{
    if (!vfs_path_valid(path) || !cursor || !name) return -EINVAL;
    if (path->dentry->node.type!=RELIEFOS_FS_TYPE_DIR) return -ENOTDIR;
    const struct mount *mount=real_mount(path->mnt);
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

/* All caller-supplied owners are in the mounted view. Reject holes before
 * creating a dentry or issuing a backend write. */
static int vfs_unmap_owner(const struct path *path, struct reliefos_permissions *owner)
{
    struct mnt_idmap *map = mnt_idmap(path->mnt);
    if (map == &nop_mnt_idmap) return 0;
    struct user_namespace *ns = path->mnt->mnt_sb->s_user_ns;
    kuid_t uid = from_vfsuid(map, ns, (vfsuid_t){ owner->uid });
    kgid_t gid = from_vfsgid(map, ns, (vfsgid_t){ owner->gid });
    if (!uid_valid(uid) || !gid_valid(gid)) return -EOVERFLOW;
    owner->uid = __kuid_val(uid);
    owner->gid = __kgid_val(gid);
    return 0;
}

int vfs_path_permissions(const struct path *path,struct reliefos_permissions *value,bool write)
{
    if(!vfs_path_valid(path) || !value)return -EINVAL;
    if(!real_mount(path->mnt)->ops->permissions)return -EOPNOTSUPP;
    struct mount *mount = real_mount(path->mnt);
    struct reliefos_permissions raw;
    if (write) {
        raw = *value;
        int err = vfs_unmap_owner(path, &raw);
        if (err) return err;
    }
    int rc = mount->ops->permissions(mount->context, path, &raw, write);
    if (!rc && !write) {
        struct mnt_idmap *map = mnt_idmap(path->mnt);
        struct user_namespace *ns = path->mnt->mnt_sb->s_user_ns;
        *value = raw;
        value->uid = __vfsuid_val(make_vfsuid(map, ns, KUIDT_INIT(raw.uid)));
        value->gid = __vfsgid_val(make_vfsgid(map, ns, KGIDT_INIT(raw.gid)));
    }
    if(!rc && write && vfs_notify_event)vfs_notify_event(path,IN_ATTRIB);
    return rc;
}

/** @brief Read attachment policy combined with current shared backing flags.
 * @param path Borrowed retained path, nullable; execution ownership required.
 * @return Supported MS bits or zero for invalid input. Readonly from either
 * owner remains effective. Pure query; no allocation/I/O/ownership transfer.
 */
uint64_t vfs_path_mount_flags(const struct path *path)
{
    return vfs_path_valid(path) ? mount_flags_to_ms(real_mount(path->mnt))|vfs_super_flags(real_mount(path->mnt)) : 0;
}

/** @brief Configure a detached attachment without mutating its shared backend.
 * @param mount Owned mount never exposed or published in a namespace.
 * @param flags Only per-mount bits and optional strictatime selector.
 * @return Zero or negative state/unsupported errno, preserving state on error.
 * A lazily detached attachment keeps its policy until retirement.
 * Inherited policy-lock changes return EPERM before publication.
 * Pure execution-owned publication, no callbacks/allocation/ownership change.
 */
int vfs_mount_set_flags(struct mount *mount,uint64_t flags)
{
    if(!mount || !mount->references)return -EINVAL;
    if(mount->mnt_ns || real_mount(mount->point.mnt) || mount->lazy_detached || mount->exposed_detached)return -EBUSY;
    if(flags&~(VFS_MOUNT_POLICY_MASK|MS_STRICTATIME))return -EOPNOTSUPP;
    uint64_t policy=vfs_policy_bits(flags);
    if (!can_change_locked_flags(mount, mount_flags_from_ms(policy))) return -EPERM;
    set_mount_flags(mount, policy);return 0;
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
int vfs_path_bind_remount(const struct path *path,uint64_t flags)
{
    if(!vfs_path_valid(path) || !real_mount(path->mnt)->mnt_ns || path->dentry!=path->mnt->mnt_root)return -EINVAL;
    if(flags&~(VFS_MOUNT_POLICY_MASK|VFS_SUPER_POLICY_MASK|MS_STRICTATIME|MS_REC))return -EOPNOTSUPP;
    struct mount *mount=real_mount(path->mnt);
    const uint64_t atime=MS_NOATIME|MS_NODIRATIME|MS_RELATIME;
    if(!(flags&(atime|MS_STRICTATIME)))flags|=mount_flags_to_ms(mount)&atime;
    else if(flags&MS_NOATIME)flags&=~MS_RELATIME;
    else flags|=MS_RELATIME;
    uint64_t policy=vfs_policy_bits(flags);
    if (!can_change_locked_flags(mount, mount_flags_from_ms(policy))) return -EPERM;
    if(mount->writers && (policy&MS_RDONLY) && !(vfs_path_mount_flags(path)&MS_RDONLY))return -EBUSY;
    set_mount_flags(mount, policy);
    vfs_namespace_changed(mount->mnt_ns);
    return 0;
}

/** @brief Apply a superblock change across all its attachments, preserving mount policy. */
int vfs_reconfigure_super(struct mount *mount, unsigned long flags, const char *options)
{
    struct super_block *sb = mount->mnt.mnt_sb;
    uint64_t shared = flags & VFS_SUPER_POLICY_MASK;
    struct mount *instance;
    if ((shared & MS_RDONLY) && !(vfs_super_flags(mount) & MS_RDONLY)) {
        list_for_each_entry(instance, &sb->s_mounts, mnt_instance)
            if (instance->writers) return -EBUSY;
    }
    int rc = 0;
    if (mount->ops->remount_options)
        rc = mount->ops->remount_options(mount->context, shared, options);
    else if (options && *options) rc = -EOPNOTSUPP;
    else if (mount->ops->remount) rc = mount->ops->remount(mount->context, shared);
    else if (shared != vfs_super_flags(mount))
        rc = (vfs_super_flags(mount) & MS_RDONLY) && !(shared & MS_RDONLY) ? -EROFS : -EOPNOTSUPP;
    if (!rc) {
        sb->s_flags = vfs_super_flags(mount);
        list_for_each_entry(instance, &sb->s_mounts, mnt_instance)
            if (instance->mnt_ns) vfs_namespace_changed(instance->mnt_ns);
    }
    return rc;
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
static int vfs_remount(const struct path *path,uint64_t flags,const char *options)
{
    if(!vfs_path_valid(path) || (!real_mount(path->mnt)->mnt_ns && !real_mount(path->mnt)->exposed_detached) ||
       path->dentry!=path->mnt->mnt_root)return -EINVAL;
    if(flags&~(VFS_MOUNT_POLICY_MASK|VFS_SUPER_POLICY_MASK|MS_STRICTATIME))return -EOPNOTSUPP;
    struct mount *mount=real_mount(path->mnt);
    const uint64_t atime=MS_NOATIME|MS_NODIRATIME|MS_RELATIME;
    uint64_t policy=vfs_policy_bits(flags),shared=flags&VFS_SUPER_POLICY_MASK;
    if(!(flags&(atime|MS_STRICTATIME)))policy|=mount_flags_to_ms(mount)&atime;
    if (!can_change_locked_flags(mount, mount_flags_from_ms(policy))) return -EPERM;
    int rc = vfs_reconfigure_super(mount, shared, options);
    if (!rc) set_mount_flags(mount, policy);
    return rc;
}

/** @brief Remount an attached or exposed unpublished filesystem.
 * @param path Retained filesystem root. @param flags Requested Linux mount policy.
 * @return Zero or negative errno, preserving policy on failure.
 */
int vfs_path_remount(const struct path *path,uint64_t flags)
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
int vfs_path_remount_options(const struct path *path,uint64_t flags,const char *options)
{
    return vfs_remount(path,flags,options);
}

int vfs_path_dirent_stat(const struct path *directory,const char *name,struct kstat *out)
{
    if(!out)return -EINVAL;*out=(struct kstat){0};
    if(!vfs_path_valid(directory) || !name || !name[0])return -EINVAL;
    if(directory->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    struct path child={0};int rc=0;
    if(!__builtin_strcmp(name,"."))vfs_path_get(directory,&child);
    else if(!__builtin_strcmp(name,"..")) {
        struct path parent={directory->mnt,directory->dentry->parent ? directory->dentry->parent : directory->dentry};
        vfs_path_get(&parent,&child);
    } else rc=vfs_path_lookup_child(directory,name,&child);
    if(!rc)rc=vfs_path_stat(&child,out);
    vfs_path_put(&child);return rc;
}

int vfs_path_new_file(const struct path *parent,const char *name,
                         const struct reliefos_permissions *value,struct path *out)
{return !out ? -EINVAL : vfs_path_create_node(parent,name,S_IFREG,value,NULL,out);}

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
static int vfs_create_member(const struct path *parent,const char *name,uint32_t type,
                             const struct reliefos_permissions *value,const char *target,
                             uint32_t device,bool create_device,uint32_t umask,struct path *out)
{
    if(out)*out=(struct path){0};
    if(!vfs_path_valid(parent) || !name || !name[0] || !value ||
       !__builtin_strcmp(name,".") || !__builtin_strcmp(name,".."))return -EINVAL;
    size_t length=0;
    for(;name[length];++length) {
        if(name[length]=='/')return -EINVAL;
        if(length>=VFS_NAME_MAX)return -ENAMETOOLONG;
    }
    if(parent->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(parent->dentry->disconnected)return -ENOENT;
    bool special=type==S_IFCHR || type==S_IFBLK;
    if(create_device && !special)return -EINVAL;
    if(!create_device && special)return -EOPNOTSUPP;
    if(!special && type!=S_IFREG && type!=S_IFDIR && type!=S_IFLNK &&
       type!=S_IFIFO && type!=S_IFSOCK)return -EOPNOTSUPP;
    if(type==S_IFLNK && (!target || !target[0]))return -ENOENT;
    if(type!=S_IFLNK && target)return -EINVAL;
    if(vfs_path_mount_flags(parent)&MS_RDONLY)return -EROFS;
    if(special && !real_mount(parent->mnt)->ops->create_device)return -EOPNOTSUPP;
    if(!special && !real_mount(parent->mnt)->ops->create_node)return -EROFS;
    struct reliefos_permissions raw = *value;
    int err = vfs_unmap_owner(parent, &raw);
    if (err) return err;
    value = &raw;
    struct dentry *reserved=NULL;
    if(out) {
        reserved=kernel_malloc(sizeof(*reserved));if(!reserved)return -ENOMEM;
        *reserved=(struct dentry){.parent=parent->dentry};
        reserved->name=kernel_malloc(length+1);
        if(!reserved->name){kernel_free(reserved);return -ENOMEM;}
        __builtin_memcpy(reserved->name,name,length+1);
    }
    struct storage_node node;void *pin=NULL;
    int rc=special ? real_mount(parent->mnt)->ops->create_device(real_mount(parent->mnt)->context,&parent->dentry->node,
                    name,type,value,device,umask,&node,reserved ? &pin : NULL) :
        real_mount(parent->mnt)->ops->create_node(real_mount(parent->mnt)->context,&parent->dentry->node,name,type,value,target,umask,&node,
                    reserved ? &pin : NULL);
    if(rc) {
        if(reserved){kernel_free(reserved->name);kernel_free(reserved);}
        return rc;
    }
    if(vfs_notify_child)vfs_notify_child(parent,IN_CREATE,0,name,type==S_IFDIR);
    if(!out)return 0;
    reserved->d_sb = parent->mnt->mnt_sb;
    reserved->node=node;reserved->backend_pin=pin;
    ++parent->dentry->references;
    reserved->next=parent->dentry->children;parent->dentry->children=reserved;
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(real_mount(parent->mnt),reserved);
    struct path created={parent->mnt,reserved};vfs_path_get(&created,out);return 0;
}

/** @brief Create a non-device member through the retained parent.
 * @param parent Held directory and attachment. @param name Literal component.
 * @param type Linux inode type. @param value Authorized owner and permissions.
 * @param target Symlink target, otherwise NULL. @param out Optional retained path.
 * @return Zero or negative errno. Failure publishes no child.
 */
int vfs_path_create_node(const struct path *parent,const char *name,uint32_t type,
                         const struct reliefos_permissions *value,const char *target,struct path *out)
{
    return vfs_create_member(parent,name,type,value,target,0,false,0,out);
}

/** @brief Create a character or block member through the retained parent.
 * @param parent Held directory and attachment. @param name Literal component.
 * @param type Linux device inode type. @param value Authorized owner and permissions.
 * @param device Encoded Linux rdev. @param out Optional retained path.
 * @return Zero or negative errno. Failure publishes no child.
 */
int vfs_path_create_device(const struct path *parent,const char *name,uint32_t type,
                           const struct reliefos_permissions *value,uint32_t device,struct path *out)
{
    return vfs_create_member(parent,name,type,value,NULL,device,true,0,out);
}

/** @copydoc vfs_path_create_masked */
int vfs_path_create_masked(const struct path *parent,const char *name,uint32_t type,
                          const struct reliefos_permissions *value,const char *target,
                          uint32_t device,uint32_t umask,struct path *out)
{
    bool special=type==S_IFCHR || type==S_IFBLK;
    return vfs_create_member(parent,name,type,value,target,device,special,umask&0777u,out);
}

int vfs_path_create_tmpfile(const struct path *parent,const struct reliefos_permissions *value,
                               uint32_t umask,bool linkable,struct path *out)
{
    if(!out)return -EINVAL;*out=(struct path){0};
    if(!vfs_path_valid(parent) || !value)return -EINVAL;
    if(parent->dentry->disconnected)return -ENOENT;
    if(parent->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(vfs_path_mount_flags(parent)&MS_RDONLY)return -EROFS;
    if(!real_mount(parent->mnt)->ops->create_tmpfile)return -EOPNOTSUPP;
    struct reliefos_permissions raw = *value;
    int err = vfs_unmap_owner(parent, &raw);
    if (err) return err;
    value = &raw;

    struct dentry *dentry=kernel_malloc(sizeof(*dentry));
    if(!dentry)return -ENOMEM;
    /* A disconnected diagnostic name is used by /proc/PID/fd readlink. */
    char *name=kernel_malloc(sizeof("#4294967295"));
    if(!name){kernel_free(dentry);return -ENOMEM;}
    *dentry=(struct dentry){.parent=parent->dentry,.disconnected=true,
        .tmpfile_linkable=linkable,.name=name,.d_sb=parent->mnt->mnt_sb};
    struct storage_node node={0};void *pin=NULL;
    int rc=real_mount(parent->mnt)->ops->create_tmpfile(real_mount(parent->mnt)->context,&parent->dentry->node,
                                               value,umask,&node,&pin);
    if(rc || !pin || node.type!=RELIEFOS_FS_TYPE_FILE) {
        if(pin)real_mount(parent->mnt)->ops->release(real_mount(parent->mnt)->context,&node,pin);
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
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(real_mount(parent->mnt),dentry);
    struct path anonymous={parent->mnt,dentry};vfs_path_get(&anonymous,out);
    return 0;
}
