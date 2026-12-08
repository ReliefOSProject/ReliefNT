/* SPDX-License-Identifier: Apache-2.0 */
#include "storage_backend.h"
#include "../../block/core/storage_internal.h"
#include "../cluster.h"
#include <linux/errno.h>

/** @brief Create a native empty member after verified selected-parent lookup.
 * @param volume Borrowed pinned instance. @param parent Actual retained directory.
 * @param name Literal non-special component. @param out Required metadata output.
 * @return Zero or negative input/existence/provider errno. Execution ownership
 * required, mutation admitted before callback; native insertion rolls back if
 * stable inode allocation fails. Internal sidecars use the same primitive
 * without recursively storing metadata for themselves.
 */
int storage_cluster_new_file(struct storage_volume *volume,const struct storage_node *parent,
                                const char *name,struct storage_node *out)
{
    if(!volume || !parent || !name || !out || parent->volume_id!=volume->volume_id)return -EINVAL;
    struct storage_node directory=*parent;
    int rc=storage_inode_refresh(&directory);if(rc)return rc;
    if(directory.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    rc=storage_backend_lookup(volume,&directory,name,out);
    if(!rc)return -EEXIST;
    if(rc!=-ENOENT)return rc;
    struct storage_volume *previous=NULL;
    rc=storage_select_node_volume(&directory,&previous);if(rc)return rc;
    storage_begin_mutation();
    const struct storage_cluster_ops *ops=volume->fs_ops ? volume->fs_ops->cluster : NULL;
    rc=ops && ops->new_file ? ops->new_file(volume,&directory,name,out) : -EOPNOTSUPP;
    storage_restore_volume(previous);return rc;
}

/** @brief Roll back only a just-created unpublished cluster member.
 * @param volume Borrowed pinned instance. @param parent Actual retained directory.
 * @param name Newly inserted component. @param node Its stable native metadata.
 * @return Zero or negative input/provider errno. Execution/mutation admission
 * required; selected native callback disconnects the key before backing reuse.
 * No old member or display pathname may be passed; no callback lock spans I/O.
 */
int storage_cluster_drop_new(struct storage_volume *volume,const struct storage_node *parent,
                               const char *name,const struct storage_node *node)
{
    if(!volume || !parent || !name || !node || parent->volume_id!=volume->volume_id)return -EINVAL;
    struct storage_volume *previous=NULL;int rc=storage_select_node_volume(parent,&previous);if(rc)return rc;
    const struct storage_cluster_ops *ops=volume->fs_ops ? volume->fs_ops->cluster : NULL;
    rc=ops && ops->drop_new ? ops->drop_new(volume,parent,name,node) : -EOPNOTSUPP;
    storage_restore_volume(previous);return rc;
}

/** @brief Create an authorized inode and reserve its native/publication metadata.
 * @param context Borrowed pinned native instance. @param parent Actual directory.
 * @param name Validated literal component. @param type Authorized Linux inode type.
 * @param value Borrowed authorized ownership/mode. @param target Optional symlink target.
 * @param device Encoded device number for a character or block inode.
 * @param umask Creation mask for files without an inherited ACL.
 * @param out Required native node output. @param pin Optional owned inode-pin output.
 * @return Zero or input/readonly/provider/metadata errno. Execution ownership
 * required. Provider creation, sidecar persistence and final publication pins
 * roll back before exposing a VFS dentry; no graph/module lock spans native I/O.
 */
static int storage_backend_create_member(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                                         const struct reliefos_permissions *value,const char *target,uint32_t device,uint32_t umask,
                                         struct storage_node *out,void **pin)
{
    if(pin)*pin=NULL;
    struct storage_volume *volume=context;
    if(!volume || !parent || !name || !value || !out || parent->volume_id!=volume->volume_id)return -EINVAL;
    const struct storage_filesystem_ops *ops=volume->fs_ops;
    if(volume->mount_flags&MS_RDONLY || (ops && (ops->flags&STORAGE_FS_READONLY)))return -EROFS;
    bool special=type==LINUX_S_IFCHR || type==LINUX_S_IFBLK;
    if(!ops || (special ? !ops->create_device : !ops->create))return -EOPNOTSUPP;
    bool sidecar=ops->flags&STORAGE_FS_SIDECAR;
    struct reliefos_permissions metadata=*value;
    if(!ops->set_acl && type!=LINUX_S_IFLNK)metadata.mode&=~umask;
    value=&metadata;
    if(sidecar && type!=LINUX_S_IFREG && type!=LINUX_S_IFDIR)return -EOPNOTSUPP;
    if(sidecar && storage_text_eq_ci(name,"LEONACL.SYS"))return -EPERM;
    struct storage_node directory=*parent;int rc=storage_inode_refresh(&directory);if(rc)return rc;
    parent=&directory;
    struct storage_volume *previous=NULL;rc=storage_select_node_volume(parent,&previous);if(rc)return rc;
    storage_begin_mutation();
    rc=special ? ops->create_device(volume,parent,name,type|(value->mode&07777),value,device,umask,out) :
        ops->create(volume,parent,name,type|(value->mode&07777),value,target,umask,out);
    if(!rc && sidecar) {
        struct storage_inode_ref *metadata_pin=NULL;rc=storage_inode_get(out,&metadata_pin);
        if(!rc)rc=storage_backend_store_child(volume,parent,name,value);
        if(!rc){metadata_pin->permissions=*value;metadata_pin->permissions.mode&=07777;metadata_pin->permissions_valid=true;}
        else {int cleanup=storage_cluster_drop_new(volume,parent,name,out);if(cleanup)rc=cleanup;}
        (void)storage_inode_put(metadata_pin);
    }
    if(!rc && pin) {
        struct storage_inode_ref *reference=NULL;rc=storage_inode_get(out,&reference);
        if(!rc)*pin=reference;
        else {
            int cleanup=sidecar ? storage_cluster_drop_new(volume,parent,name,out) :
                ops->remove ? ops->remove(volume,parent,name,out,type==LINUX_S_IFDIR) : -EOPNOTSUPP;
            if(cleanup)rc=cleanup;storage_cache_invalidate();
        }
    }
    storage_restore_volume(previous);return rc;
}

/** @brief Create a non-device native member with publication rollback.
 * @param context Borrowed native instance. @param parent Actual directory.
 * @param name Literal component. @param type Linux inode type.
 * @param value Final permissions. @param target Symlink target, otherwise NULL.
 * @param umask Creation mask for files without an inherited ACL.
 * @param out Required node output. @param pin Optional owned inode pin.
 * @return Zero or negative errno. Failed publication rolls back the member.
 */
int storage_backend_create_node(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                                const struct reliefos_permissions *value,const char *target,uint32_t umask,
                                struct storage_node *out,void **pin)
{
    return storage_backend_create_member(context,parent,name,type,value,target,0,umask,out,pin);
}

/** @brief Create a device native member with publication rollback.
 * @param context Borrowed native instance. @param parent Actual directory.
 * @param name Literal component. @param type Linux device inode type.
 * @param value Final permissions. @param device Encoded Linux rdev.
 * @param umask Creation mask for files without an inherited ACL.
 * @param out Required node output. @param pin Optional owned inode pin.
 * @return Zero or negative errno. Failed publication rolls back the member.
 */
int storage_backend_create_device(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                                  const struct reliefos_permissions *value,uint32_t device,uint32_t umask,
                                  struct storage_node *out,void **pin)
{
    return storage_backend_create_member(context,parent,name,type,value,NULL,device,umask,out,pin);
}

/** @brief Create a native zero-link file and retain its orphan cleanup owner.
 * @param context Borrowed pinned filesystem instance. @param parent Actual directory.
 * @param value Final requested owner/mode. @param umask Creation mask.
 * @param out Required inode result. @param pin Receives one owned cleanup pin.
 * @return Zero or negative validation/readonly/provider/allocation errno.
 * The native provider creates the inode and obtains its core pin as one
 * operation. No directory entry is synthesized or published.
 */
int storage_backend_create_tmpfile(void *context,const struct storage_node *parent,
                                      const struct reliefos_permissions *value,uint32_t umask,
                                      struct storage_node *out,void **pin)
{
    if(pin)*pin=NULL;
    struct storage_volume *volume=context;
    if(!volume || !parent || !value || !out || !pin || parent->volume_id!=volume->volume_id)return -EINVAL;
    if(parent->type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(volume->mount_flags&MS_RDONLY || (volume->fs_ops && (volume->fs_ops->flags&STORAGE_FS_READONLY)))return -EROFS;
    const struct storage_filesystem_ops *ops=volume->fs_ops;
    if(!ops || !ops->create_tmpfile)return -EOPNOTSUPP;
    struct storage_node directory=*parent;
    int rc=storage_inode_refresh(&directory);if(rc)return rc;
    struct reliefos_permissions metadata=*value;
    if(!ops->set_acl)metadata.mode&=~umask;
    struct storage_volume *previous=NULL;rc=storage_select_node_volume(&directory,&previous);if(rc)return rc;
    storage_begin_mutation();
    struct storage_inode_ref *reference=NULL;
    rc=ops->create_tmpfile(volume,&directory,&metadata,umask,out,&reference);
    if(!rc && (!reference || out->type!=RELIEFOS_FS_TYPE_FILE || out->volume_id!=volume->volume_id))rc=-EIO;
    if(!rc) {
        *pin=reference;
        storage_cache_invalidate();
    } else if(reference) {
        (void)storage_inode_put(reference);
    }
    storage_restore_volume(previous);return rc;
}
