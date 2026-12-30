/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <linux/fs.h>
#include <linux/mount.h>

/** @brief Determine terminal deletion before a committed unlink or replacement.
 * @param path Borrowed retained target path.
 * @return Zero for a nonterminal inode or no watchers, one for a known last
 * link, two if stat failed and a final recheck
 * is needed. No result changes the mutation status. Execution writer keeps
 * the borrowed path and provider live; no reference is acquired.
 */
static unsigned vfs_notify_last_link(const struct path *path)
{
    if(!vfs_notify_interested || !vfs_notify_interested())return 0;
    if(path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return 1;
    struct kstat status;
    int rc=vfs_path_stat(path,&status);
    return rc ? 2 : status.nlink<=1 ? 1 : 0;
}

/** @brief Remove a retained member without crossing a mountpoint.
 * @param ns Borrowed execution-owned namespace. @param path Retained member,
 * possibly in an attachment retained after lazy detach.
 * @param directory True for rmdir, false for unlink.
 * @return Zero or negative policy/type/provider errno.
 */
int vfs_path_remove(struct mnt_namespace *ns,const struct path *path,bool directory)
{
    if(!ns || !vfs_path_valid(path))return -EINVAL;
    if(!vfs_path_walkable(ns,path))return -EXDEV;
    if(path->dentry->disconnected)return -ENOENT;
    if(path->dentry==path->mnt->mnt_root || vfs_path_covered(ns,path))return -EBUSY;
    if((path->dentry->node.type==RELIEFOS_FS_TYPE_DIR)!=directory)
        return directory ? -ENOTDIR : -EISDIR;
    if(vfs_path_mount_flags(path)&MS_RDONLY)return -EROFS;
    if(!real_mount(path->mnt)->ops->remove_node)return -EROFS;
    struct reliefos_permissions mode;
    int rc=vfs_path_permissions(path,&mode,false);
    unsigned terminal=!rc ? vfs_notify_last_link(path) : 0;
    if(!rc)rc=real_mount(path->mnt)->ops->remove_node(real_mount(path->mnt)->context,path,directory);
    if(!rc) {
        if(!directory && vfs_notify_inode)vfs_notify_inode(path,IN_ATTRIB);
        if(vfs_notify_child && path->dentry->parent) {
            struct path parent={path->mnt,path->dentry->parent};
            vfs_notify_child(&parent,IN_DELETE,0,path->dentry->name,directory);
        }
        if(terminal && vfs_notify_terminal)vfs_notify_terminal(path,terminal==2);
        vfs_path_unlinked(path);
    }
    return rc;
}

/** @copydoc vfs_path_rename2 */
int vfs_path_rename2(struct mnt_namespace *ns,const struct path *source,
                      const struct path *parent,const char *name,uint32_t flags)
{
    struct vfs_rename *change=NULL;
    bool exchange=flags==RENAME_EXCHANGE;
    int rc=vfs_rename_prepare(ns,source,parent,name,exchange,&change);if(rc)return rc;
    const struct vfs_backend_ops *ops=real_mount(source->mnt)->ops;
    bool target_exists=vfs_path_valid(&change->target);
    if(!flags && change->same){vfs_rename_abort(change);return 0;}
    if(vfs_path_mount_flags(source)&MS_RDONLY)rc=-EROFS;
    else if((flags&RENAME_NOREPLACE) && target_exists)rc=-EEXIST;
    else if(exchange && !ops->rename_exchange)rc=-EINVAL;
    else if(flags && !exchange && (flags!=RENAME_NOREPLACE || !ops->rename_noreplace))rc=-EINVAL;
    else if(!flags && !ops->rename_node)rc=-EROFS;
    if(!rc && exchange && change->same){vfs_rename_abort(change);return 0;}
    struct reliefos_permissions mode;
    if(!rc)rc=vfs_path_permissions(source,&mode,false);
    if(!rc && target_exists)rc=vfs_path_permissions(&change->target,&mode,false);
    unsigned terminal=!rc && target_exists && !exchange ? vfs_notify_last_link(&change->target) : 0;
    bool committed=false;
    if(!rc) {
        void *context=real_mount(source->mnt)->context;
        if(exchange)rc=ops->rename_exchange(context,source,parent,name,&committed);
        else if(flags)rc=ops->rename_noreplace(context,source,parent,name,&committed);
        else rc=ops->rename_node(context,source,parent,name,&change->target,&committed);
    }
    if(committed) {
        if(vfs_notify_rename) {
            if(exchange) {
                struct path original={source->mnt,source->dentry->parent};
                vfs_notify_rename(source,parent,name,NULL);
                vfs_notify_rename(&change->target,&original,source->dentry->name,NULL);
            } else vfs_notify_rename(source,parent,name,&change->target);
        }
        if(terminal && vfs_notify_terminal)vfs_notify_terminal(&change->target,terminal==2);
        vfs_rename_commit(change);
        return rc==-EAGAIN ? -EIO : rc;
    }
    vfs_rename_abort(change);return rc ? rc : -EIO;
}

/** @copydoc vfs_path_rename */
int vfs_path_rename(struct mnt_namespace *ns,const struct path *source,
                       const struct path *parent,const char *name)
{ return vfs_path_rename2(ns,source,parent,name,0); }

/** @brief Link a live inode within one writable attachment.
 * @param ns Borrowed execution-owned namespace. @param source Retained inode.
 * @param parent Retained directory on the same attachment; lazy detach does
 * not revoke a held attachment. @param name Borrowed destination basename.
 * @return Zero or negative preflight/provider errno.
 */
int vfs_path_link(struct mnt_namespace *ns,const struct path *source,
                     const struct path *parent,const char *name)
{
    if(!ns || !name || !vfs_path_valid(source) || !vfs_path_valid(parent))return -EINVAL;
    if(source->dentry->node.type==RELIEFOS_FS_TYPE_DIR)return -EPERM;
    if(parent->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(parent->dentry->disconnected)return -ENOENT;
    if(source->mnt != parent->mnt || !vfs_path_walkable(ns,source))return -EXDEV;
    if(vfs_path_mount_flags(source)&MS_RDONLY)return -EROFS;
    struct path existing={0};int rc=vfs_path_lookup_child(parent,name,&existing);
    if(!rc){vfs_path_put(&existing);return -EEXIST;}
    if(rc!=-ENOENT)return rc;
    struct kstat attributes;
    rc=vfs_path_stat(source,&attributes);
    if(rc)return rc;
    if(!attributes.nlink && !source->dentry->tmpfile_linkable)return -ENOENT;
    int (*link_node)(void *,const struct storage_node *,const struct storage_node *,const char *)=
        attributes.nlink ? real_mount(source->mnt)->ops->link_node : real_mount(source->mnt)->ops->link_tmpfile_node;
    if(!link_node)return -EOPNOTSUPP;
    rc=link_node(real_mount(source->mnt)->context,
        &source->dentry->node,&parent->dentry->node,name);
    if(!rc) {
        source->dentry->tmpfile_linkable=false;
        if(vfs_notify_inode)vfs_notify_inode(source,IN_ATTRIB);
        if(vfs_notify_child)vfs_notify_child(parent,IN_CREATE,0,name,false);
    }
    return rc;
}
