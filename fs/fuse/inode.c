/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/fs.h>
#include <linux/errno.h>
#include <reliefnt/heap.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/sched.h>

#define FUSE_STATFS_MAGIC 0x65735546u

/** @brief Resolve an inode ID in this endpoint's registry.
 * @param connection Borrowed endpoint. @param id Daemon node ID.
 * @return Borrowed inode or NULL. */
static struct fuse_inode *fuse_find_inode(struct fuse_connection *connection,uint64_t id)
{
    for (struct fuse_inode *inode=connection->inodes; inode; inode=inode->next)
        if (inode->id==id) return inode;
    return NULL;
}

/** @brief Allocate and publish a pinned inode.
 * @param connection Borrowed endpoint. @param id Unused daemon node ID.
 * @param generation Daemon-issued inode generation.
 * @return Owned inode or NULL on allocation failure. */
static struct fuse_inode *fuse_add_inode(struct fuse_connection *connection,uint64_t id,uint64_t generation)
{
    struct fuse_inode *inode=kernel_malloc(sizeof(*inode));
    if (!inode) return NULL;
    *inode=(struct fuse_inode){.next=connection->inodes,.id=id,.generation=generation,.references=1};
    connection->inodes=inode;
    return inode;
}

/** @copydoc fuse_inode_get */
struct fuse_inode *fuse_inode_get(struct fuse_connection *connection,uint64_t id)
{
    struct fuse_inode *inode=fuse_find_inode(connection,id);
    if (inode) ++inode->references;
    return inode;
}

/** @brief Return daemon-side lookup references without waiting for delivery.
 * @param connection Borrowed endpoint. @param id Daemon node ID. @param count Lookup references. */
static void fuse_forget(struct fuse_connection *connection,uint64_t id,uint64_t count)
{
    if (!count || id<=FUSE_ROOT_ID || connection->disconnected) return;
    const struct fuse_forget_in input={.nlookup=count};
    if (fuse_send(connection,FUSE_FORGET,id,&input,sizeof(input),false))
        fuse_disconnect(connection,-ENOTCONN);
}

/** @copydoc fuse_inode_put */
void fuse_inode_put(struct fuse_connection *connection,struct fuse_inode *inode)
{
    if (!inode || --inode->references) return;
    struct fuse_inode **link=&connection->inodes;
    while (*link!=inode) link=&(*link)->next;
    *link=inode->next;
    struct storage_node key=fuse_cache_node(connection,inode);
    page_cache_forget_node(&key);
    fuse_forget(connection,inode->id,inode->lookups);
    kernel_free(inode);
}

/** @copydoc fuse_invalidate_inode */
int fuse_invalidate_inode(struct fuse_connection *connection,
                          const struct fuse_notify_inval_inode_out *notice)
{
    struct fuse_inode *inode=fuse_find_inode(connection,notice->ino);
    if (!inode) return -ENOENT;
    ++inode->cache_seq;
    inode->size_known=false;
    if (notice->off>=0) {
        struct storage_node key=fuse_cache_node(connection,inode);
        uint64_t start=(uint64_t)notice->off;
        uint64_t length=notice->len>0 ? (uint64_t)notice->len : UINT64_MAX-start;
        page_cache_invalidate_mappings(&key,start,length);
    }
    return 0;
}

/** @copydoc fuse_root */
int fuse_root(struct fuse_connection *connection,struct storage_node *out)
{
    if (!fuse_add_inode(connection,FUSE_ROOT_ID,0)) return -ENOMEM;
    *out=(struct storage_node){.type=RELIEFOS_FS_TYPE_DIR,.flags=STORAGE_NODE_FLAG_FUSE,
        .entry_id=FUSE_ROOT_ID,.volume_id=connection->cache_id};
    return 0;
}

/** @copydoc fuse_free_root */
void fuse_free_root(struct fuse_connection *connection)
{ fuse_inode_put(connection,fuse_find_inode(connection,FUSE_ROOT_ID)); }

/** @brief Retire the mount and let the daemon finish outstanding lifecycle messages.
 * @param context Owned mount reference, consumed. */
static void fuse_destroy(void *context)
{
    struct fuse_connection *connection=context;
    connection->retired=true;
    fuse_free_root(connection);
    if (!connection->mounted || connection->disconnected) fuse_unclaim_block(connection);
    else if (!connection->initialized || fuse_send(connection,FUSE_DESTROY,0,NULL,0,true))
        fuse_disconnect(connection,-ENOTCONN);
    fuse_connection_put(connection);
}

/** @brief Return the lookup reference delivered by the daemon.
 * @param request Completed entry exchange, possibly with a pinned inode. */
static void fuse_dispose_entry(struct fuse_request *request)
{
    if (request->pin) fuse_inode_put(request->connection,request->pin);
    else if (!request->result && request->reply_size==sizeof(struct fuse_entry_out)) {
        const struct fuse_entry_out *entry=fuse_reply(request);
        fuse_forget(request->connection,entry->nodeid,1);
    }
}

/** @brief Convert wire mode bits to the internal VFS inode type.
 * @param mode Linux mode including type. @return VFS type or zero if invalid. */
static uint32_t fuse_type(uint32_t mode)
{
    switch (mode&LINUX_S_IFMT) {
    case LINUX_S_IFREG: return RELIEFOS_FS_TYPE_FILE;
    case LINUX_S_IFDIR: return RELIEFOS_FS_TYPE_DIR;
    case LINUX_S_IFLNK: return RELIEFOS_FS_TYPE_SYMLINK;
    case LINUX_S_IFBLK: case LINUX_S_IFCHR: return RELIEFOS_FS_TYPE_DEVICE;
    case LINUX_S_IFIFO: return RELIEFOS_FS_TYPE_FIFO;
    case LINUX_S_IFSOCK: return RELIEFOS_FS_TYPE_SOCKET;
    default: return 0;
    }
}

/** @brief Preserve one lookup reference and decode a FUSE entry.
 * @param request Borrowed completed exchange. @param out Vnode output.
 * @param pin Optional owned vnode pin output. @return Zero or negative errno. */
static int fuse_entry(struct fuse_request *request,struct storage_node *out,void **pin)
{
    if (request->reply_size!=sizeof(struct fuse_entry_out)) return -EIO;
    const struct fuse_entry_out *entry=fuse_reply(request);
    if (!entry->nodeid) return -ENOENT;
    uint32_t type=fuse_type(entry->attr.mode);
    if (!type || entry->nodeid==FUSE_ROOT_ID || entry->attr.size>INT64_MAX) return -EIO;
    struct fuse_connection *connection=request->connection;
    struct fuse_inode *inode=request->pin;
    if (!inode) {
        inode=fuse_find_inode(connection,entry->nodeid);
        if (inode) {
            if (inode->generation!=entry->generation || inode->lookups==UINT64_MAX) return -EIO;
            ++inode->references;
        } else inode=fuse_add_inode(connection,entry->nodeid,entry->generation);
        if (!inode) return -ENOMEM;
        ++inode->lookups;
        request->pin=inode;
    }
    uint32_t flags=STORAGE_NODE_FLAG_FUSE;
    if (type==RELIEFOS_FS_TYPE_DEVICE) flags|=STORAGE_NODE_FLAG_RDEV;
    if ((entry->attr.mode&LINUX_S_IFMT)==LINUX_S_IFBLK) flags|=STORAGE_NODE_FLAG_DEV_BLOCK;
    *out=fuse_cache_node(connection,inode);
    out->type=type;
    out->flags=flags;
    out->size=entry->attr.size;
    if (!inode->size_known && type==RELIEFOS_FS_TYPE_FILE) {
        inode->size=out->size;
        inode->size_known=true;
    }
    if (pin) {
        ++inode->references;
        *pin=inode;
    }
    return 0;
}

/** @brief Look up a literal directory member. @param context Mounted endpoint.
 * @param parent Held directory. @param name Literal component. @param out Vnode output.
 * @return Zero or negative errno. */
static int fuse_lookup(void *context,const struct storage_node *parent,const char *name,struct storage_node *out)
{
    struct fuse_request *request;
    int rc=fuse_call(context,FUSE_LOOKUP,parent->entry_id,name,__builtin_strlen(name)+1,NULL,0,
                     sizeof(struct fuse_entry_out),fuse_dispose_entry,&request);
    return rc ? rc : fuse_entry(request,out,NULL);
}

/** @brief Pin an exact inode for a dentry. @param context Mounted endpoint.
 * @param node Borrowed vnode. @param pin Owned output. @return Zero or negative ESTALE. */
static int fuse_retain(void *context,const struct storage_node *node,void **pin)
{
    struct fuse_inode *inode=fuse_find_inode(context,node->entry_id);
    uint64_t generation=(uint64_t)node->mount_generation<<32|node->inode_generation;
    if (!inode || inode->generation!=generation) return -ESTALE;
    ++inode->references;
    *pin=inode;
    return 0;
}

/** @brief Drop a dentry's inode pin. @param context Mounted endpoint.
 * @param node Borrowed vnode. @param pin Owned inode reference. */
static void fuse_release(void *context,const struct storage_node *node,void *pin)
{
    (void)node;
    fuse_inode_put(context,pin);
}

/** @brief Compare daemon identities. @param context Shared mount.
 * @param left First vnode. @param right Second vnode. @return True for the same inode. */
static bool fuse_same_node(void *context,const struct storage_node *left,const struct storage_node *right)
{
    (void)context;
    return left->entry_id==right->entry_id && left->inode_generation==right->inode_generation &&
        left->mount_generation==right->mount_generation;
}

/** @brief Fetch and validate live inode attributes. @param context Mounted endpoint.
 * @param path Borrowed inode path. @param out POSIX attributes. @return Zero or negative errno. */
static int fuse_getattr(void *context,const struct vfs_path *path,struct linux_stat_abi *out)
{
    const struct storage_node *node=vfs_path_node(path);
    const struct fuse_getattr_in input={0};
    struct fuse_request *request;
    int rc=fuse_call(context,FUSE_GETATTR,node->entry_id,&input,sizeof(input),NULL,0,
                     sizeof(struct fuse_attr_out),NULL,&request);
    if (rc) return rc;
    if (request->reply_size!=sizeof(struct fuse_attr_out)) return -EIO;
    const struct fuse_attr *attr=&((const struct fuse_attr_out *)fuse_reply(request))->attr;
    if (fuse_type(attr->mode)!=node->type || attr->size>INT64_MAX || attr->blocks>INT64_MAX ||
        attr->atimensec>=1000000000u || attr->mtimensec>=1000000000u || attr->ctimensec>=1000000000u)
        return -EIO;
    const struct fuse_connection *connection=context;
    if (request->inode && node->type==RELIEFOS_FS_TYPE_FILE) {
        request->inode->size=attr->size;
        request->inode->size_known=true;
    }
    *out=(struct linux_stat_abi){.st_dev=connection->device,.st_ino=attr->ino,.st_nlink=attr->nlink,
        .st_mode=attr->mode,.st_uid=attr->uid,.st_gid=attr->gid,.st_rdev=attr->rdev,
        .st_size=attr->size,.st_blocks=attr->blocks,.st_blksize=attr->blksize ? attr->blksize : 4096,
        .atime_sec=(int64_t)attr->atime,.atime_nsec=attr->atimensec,
        .mtime_sec=(int64_t)attr->mtime,.mtime_nsec=attr->mtimensec,
        .ctime_sec=(int64_t)attr->ctime,.ctime_nsec=attr->ctimensec};
    return 0;
}

/** @brief Change attributes on this inode. @param connection Mounted endpoint.
 * @param node Held vnode. @param input Prepared Linux SETATTR data. @return Zero or negative errno. */
static int fuse_setattr(struct fuse_connection *connection,const struct storage_node *node,
                        const struct fuse_setattr_in *input)
{
    if (!input->valid) return 0;
    struct fuse_request *request;
    int rc=fuse_call(connection,FUSE_SETATTR,node->entry_id,input,sizeof(*input),NULL,0,
                     sizeof(struct fuse_attr_out),NULL,&request);
    if (rc) return rc;
    return request->reply_size==sizeof(struct fuse_attr_out) ? 0 : -EIO;
}

/** @brief Enforce the endpoint's access policy before inode operations.
 * @param context Mounted endpoint. @param path Actual inode path. @param task Accessing task.
 * @param access POSIX mask. @return Zero, EACCES, or EOPNOTSUPP for generic DAC. */
static int fuse_access(void *context,const struct vfs_path *path,const struct task *task,uint32_t access)
{
    struct fuse_connection *connection=context;
    if (!fuse_allowed(connection,task)) return -EACCES;
    if (connection->default_permissions) return -EOPNOTSUPP;
    if (!access) return 0;
    const struct fuse_access_in input={.mask=access};
    struct fuse_request *request;
    int rc=fuse_call(connection,FUSE_ACCESS,vfs_path_node(path)->entry_id,&input,sizeof(input),NULL,0,0,NULL,&request);
    return rc==-ENOSYS ? 0 : rc;
}

/** @brief Report or update inode permissions after VFS authorization.
 * @param context Mounted endpoint. @param path Held vnode path. @param value Permissions.
 * @param write True to update; false to read. @return Zero or negative errno. */
static int fuse_permissions(void *context,const struct vfs_path *path,struct reliefos_permissions *value,bool write)
{
    struct linux_stat_abi stat;
    int rc=fuse_getattr(context,path,&stat);
    if (rc) return rc;
    if (!write) {
        *value=(struct reliefos_permissions){.mode=stat.st_mode&07777,.uid=stat.st_uid,.gid=stat.st_gid};
        return 0;
    }
    struct fuse_setattr_in input={0};
    if ((stat.st_mode&07777)!=(value->mode&07777)) { input.valid|=FATTR_MODE; input.mode=value->mode&07777; }
    if (stat.st_uid!=value->uid) { input.valid|=FATTR_UID; input.uid=value->uid; }
    if (stat.st_gid!=value->gid) { input.valid|=FATTR_GID; input.gid=value->gid; }
    return fuse_setattr(context,vfs_path_node(path),&input);
}

/** @brief Retrieve the selected symlink target. @param context Mounted endpoint.
 * @param node Held symlink. @param buffer Target output. @param capacity Maximum bytes.
 * @param length Output byte count. @return Zero or negative errno. */
static int fuse_readlink(void *context,const struct storage_node *node,char *buffer,size_t capacity,size_t *length)
{
    struct fuse_request *request;
    int rc=fuse_call(context,FUSE_READLINK,node->entry_id,NULL,0,NULL,0,VFS_PATH_MAX,NULL,&request);
    if (rc) return rc;
    const char *target=fuse_reply(request);
    size_t size=request->reply_size;
    if (!size) return -EIO;
    for (size_t i=0; i<size; ++i) if (!target[i]) return -EIO;
    if (size>capacity) size=capacity;
    __builtin_memcpy(buffer,target,size);
    *length=size;
    return 0;
}

/** @brief Return filesystem capacity and identity. @param context Mounted endpoint.
 * @param node Held vnode. @param out Linux statfs output. @return Zero or negative errno. */
static int fuse_statfs(void *context,const struct storage_node *node,struct linux_statfs_abi *out)
{
    const struct fuse_connection *connection=context;
    struct fuse_request *request;
    int rc=fuse_call(context,FUSE_STATFS,node->entry_id,NULL,0,NULL,0,sizeof(struct fuse_statfs_out),NULL,&request);
    if (rc) return rc;
    if (request->reply_size!=sizeof(struct fuse_statfs_out)) return -EIO;
    const struct fuse_kstatfs *stat=&((const struct fuse_statfs_out *)fuse_reply(request))->st;
    *out=(struct linux_statfs_abi){.f_type=FUSE_STATFS_MAGIC,.f_bsize=stat->bsize,.f_blocks=stat->blocks,
        .f_bfree=stat->bfree,.f_bavail=stat->bavail,.f_files=stat->files,.f_ffree=stat->ffree,
        .f_fsid={(int32_t)connection->device,(int32_t)(connection->device>>32)},
        .f_namelen=stat->namelen,.f_frsize=stat->frsize ? stat->frsize : stat->bsize};
    return 0;
}

/** @brief Report superblock policy. @param context Mounted endpoint. @return Shared Linux flags. */
static uint64_t fuse_mount_flags(void *context)
{ return ((const struct fuse_connection *)context)->flags; }

/** @brief Synchronize and reconfigure shared mount policy without replacing the daemon.
 * @param context Mounted endpoint. @param flags Requested shared VFS policy.
 * @return Zero, pending retry, or negative errno. The original daemon cannot
 * be promoted from a read-only NTFS open to a writable one.
 */
static int fuse_remount(void *context,uint64_t flags)
{
    struct fuse_connection *connection=context;
    if (flags&(MS_LAZYTIME|MS_DIRSYNC)) return -EOPNOTSUPP;
    if (!(flags&MS_RDONLY) && connection->mounted_readonly) return -EROFS;
    if (fuse_check_media(connection) || connection->disconnected) return -ENOTCONN;
    if ((flags&MS_RDONLY) && !(connection->flags&MS_RDONLY) && connection->open_writers) return -EBUSY;
    int rc=fuse_sync(connection,NULL,true,false);
    if (!rc) connection->flags=flags;
    return rc;
}

/** @brief Resize the held inode. @param context Mounted endpoint. @param node Held vnode.
 * @param length Requested size. @return Zero or negative errno. */
static int fuse_truncate(void *context,struct storage_node *node,uint64_t length)
{
    const struct fuse_setattr_in input={.valid=FATTR_SIZE,.size=length};
    int rc=storage_inode_mutation_allowed(node);
    if (!rc) rc=fuse_inode_write_lock(context,node);
    if (!rc) rc=fuse_setattr(context,node,&input);
    if (!rc) node->size=length;
    return rc;
}

/** @brief Apply explicit or daemon-sampled POSIX times. @param context Mounted endpoint.
 * @param node Held vnode. @param atime Access time or UTIME_NOW, NULL to omit.
 * @param mtime Modification time or UTIME_NOW, NULL to omit.
 * @return Zero or negative errno. */
static int fuse_utimens(void *context,const struct storage_node *node,
                        const struct linux_timespec *atime,const struct linux_timespec *mtime)
{
    struct fuse_setattr_in input={0};
    if (atime) {
        input.valid|=FATTR_ATIME;
        if (atime->tv_nsec==LINUX_UTIME_NOW) input.valid|=FATTR_ATIME_NOW;
        else { input.atime=atime->tv_sec; input.atimensec=atime->tv_nsec; }
    }
    if (mtime) {
        input.valid|=FATTR_MTIME;
        if (mtime->tv_nsec==LINUX_UTIME_NOW) input.valid|=FATTR_MTIME_NOW;
        else { input.mtime=mtime->tv_sec; input.mtimensec=mtime->tv_nsec; }
    }
    return fuse_setattr(context,node,&input);
}

/** @brief Create a new directory entry and acquire its returned vnode.
 * @param context Mounted endpoint. @param parent Held directory. @param name New basename.
 * @param type Linux inode type. @param mode Authorized mode/owner. @param target Optional symlink target.
 * @param device Device number for special inodes. @param umask Creation mask.
 * @param out New vnode. @param pin Optional owned vnode pin. @return Zero or negative errno. */
static int fuse_create(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                       const struct reliefos_permissions *mode,const char *target,uint32_t device,
                       uint32_t umask,struct storage_node *out,void **pin)
{
    struct fuse_request *request;
    uint32_t name_size=__builtin_strlen(name)+1;
    uint32_t bits=type|(mode->mode&07777&~umask);
    int rc;
    if (type==LINUX_S_IFDIR) {
        const struct fuse_mkdir_in input={.mode=bits,.umask=umask};
        rc=fuse_call(context,FUSE_MKDIR,parent->entry_id,&input,sizeof(input),name,name_size,
                     sizeof(struct fuse_entry_out),fuse_dispose_entry,&request);
    } else if (type==LINUX_S_IFLNK) {
        rc=fuse_call(context,FUSE_SYMLINK,parent->entry_id,name,name_size,target,__builtin_strlen(target)+1,
                     sizeof(struct fuse_entry_out),fuse_dispose_entry,&request);
    } else {
        const struct fuse_mknod_in input={.mode=bits,.rdev=device,.umask=umask};
        rc=fuse_call(context,FUSE_MKNOD,parent->entry_id,&input,sizeof(input),name,name_size,
                     sizeof(struct fuse_entry_out),fuse_dispose_entry,&request);
    }
    return rc ? rc : fuse_entry(request,out,pin);
}

/** @brief Create a non-device entry. @param context Mounted endpoint. @param parent Held directory.
 * @param name New basename. @param type Linux inode type. @param mode Authorized mode/owner.
 * @param target Optional symlink target. @param umask Creation mask. @param out New vnode.
 * @param pin Optional owned vnode pin. @return Zero or negative errno. */
static int fuse_create_node(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                            const struct reliefos_permissions *mode,const char *target,uint32_t umask,
                            struct storage_node *out,void **pin)
{ return fuse_create(context,parent,name,type,mode,target,0,umask,out,pin); }

/** @brief Create a special device entry. @param context Mounted endpoint. @param parent Held directory.
 * @param name New basename. @param type Linux inode type. @param mode Authorized mode/owner.
 * @param device Device number. @param umask Creation mask. @param out New vnode.
 * @param pin Optional owned vnode pin. @return Zero or negative errno. */
static int fuse_create_device(void *context,const struct storage_node *parent,const char *name,uint32_t type,
                              const struct reliefos_permissions *mode,uint32_t device,uint32_t umask,
                              struct storage_node *out,void **pin)
{ return fuse_create(context,parent,name,type,mode,NULL,device,umask,out,pin); }

/** @brief Remove a retained name. @param context Mounted endpoint. @param path Held child.
 * @param directory True for rmdir. @return Zero or negative errno. */
static int fuse_remove(void *context,const struct vfs_path *path,bool directory)
{
    const char *name=vfs_path_name(path);
    struct fuse_request *request;
    return fuse_call(context,directory ? FUSE_RMDIR : FUSE_UNLINK,path->dentry->parent->node.entry_id,
                     name,__builtin_strlen(name)+1,NULL,0,0,NULL,&request);
}

/** @brief Move a name with the daemon's atomic replacement policy.
 * @param connection Mounted endpoint. @param source Held child.
 * @param parent New directory. @param name Destination basename.
 * @param flags Zero for ordinary rename, RENAME_NOREPLACE or RENAME_EXCHANGE.
 * @param committed Receives true after successful daemon reply. @return Zero or negative errno. */
static int fuse_move(struct fuse_connection *connection,const struct vfs_path *source,
                      const struct vfs_path *parent,const char *name,uint32_t flags,bool *committed)
{
    if (flags && connection->initialized && (connection->minor<23 || connection->no_rename2)) return -EINVAL;
    const struct fuse_rename2_in input={.newdir=vfs_path_node(parent)->entry_id,.flags=flags};
    char names[2*(VFS_NAME_MAX+1)];
    const char *old=vfs_path_name(source);
    size_t first=__builtin_strlen(old)+1,second=__builtin_strlen(name)+1;
    __builtin_memcpy(names,old,first);
    __builtin_memcpy(names+first,name,second);
    struct fuse_request *request;
    int rc=fuse_call(connection,flags ? FUSE_RENAME2 : FUSE_RENAME,
        source->dentry->parent->node.entry_id,&input,flags ? sizeof(input) : sizeof(struct fuse_rename_in),
        names,first+second,0,NULL,&request);
    if (flags && rc==-ENOSYS) {
        connection->no_rename2=true;
        return -EINVAL;
    }
    *committed=!rc;
    return rc;
}

/** @brief Rename a member, optionally replacing another inode.
 * @param context Mounted endpoint. @param source Held child. @param parent New directory.
 * @param name Destination basename. @param target Optional held replacement.
 * @param committed Receives true on commit. @return Zero or negative errno. */
static int fuse_rename(void *context,const struct vfs_path *source,const struct vfs_path *parent,
                       const char *name,const struct vfs_path *target,bool *committed)
{
    (void)target;
    return fuse_move(context,source,parent,name,0,committed);
}

/** @brief Request a daemon-side rename that fails on an existing destination.
 * @param context Mounted endpoint. @param source Held child. @param parent New directory.
 * @param name Destination basename. @param committed Receives true on commit.
 * @return Zero or negative errno, including EINVAL for daemons lacking RENAME2. */
static int fuse_rename_noreplace(void *context,const struct vfs_path *source,
                                 const struct vfs_path *parent,const char *name,bool *committed)
{ return fuse_move(context,source,parent,name,RENAME_NOREPLACE,committed); }

/** @brief Request a daemon-side atomic exchange of two existing names.
 * @param context Mounted endpoint. @param source Held child.
 * @param parent Destination directory. @param name Destination basename.
 * @param committed Receives true on commit.
 * @return Zero or negative errno, including EINVAL for daemons lacking RENAME2.
 */
static int fuse_rename_exchange(void *context,const struct vfs_path *source,
                                const struct vfs_path *parent,const char *name,bool *committed)
{ return fuse_move(context,source,parent,name,RENAME_EXCHANGE,committed); }

/** @brief Make a hard link. @param context Mounted endpoint. @param source Held source inode.
 * @param parent Held directory. @param name New basename. @return Zero or negative errno. */
static int fuse_link(void *context,const struct storage_node *source,const struct storage_node *parent,
                     const char *name)
{
    const struct fuse_link_in input={.oldnodeid=source->entry_id};
    struct fuse_request *request;
    int rc=fuse_call(context,FUSE_LINK,parent->entry_id,&input,sizeof(input),name,__builtin_strlen(name)+1,
                     sizeof(struct fuse_entry_out),fuse_dispose_entry,&request);
    struct storage_node node;
    return rc ? rc : fuse_entry(request,&node,NULL);
}

#define FUSE_XATTR_LIMIT 65536u

/** @brief Fetch a named attribute value or its required size.
 * @param context Mounted endpoint. @param node Held inode.
 * @param name Qualified attribute name. @param value Output bytes.
 * @param capacity Output capacity, zero for a size query.
 * @param length Receives the value length. @return Zero or negative errno. */
static int fuse_getxattr(void *context,const struct storage_node *node,const char *name,
                         void *value,uint32_t capacity,uint32_t *length)
{
    const struct fuse_getxattr_in input={.size=capacity};
    struct fuse_request *request;
    int rc=fuse_call(context,FUSE_GETXATTR,node->entry_id,&input,sizeof(input),
                     name,__builtin_strlen(name)+1,capacity ? capacity : sizeof(struct fuse_getxattr_out),
                     NULL,&request);
    if (rc) return rc==-ENOSYS ? -EOPNOTSUPP : rc;
    if (!capacity) {
        if (request->reply_size!=sizeof(struct fuse_getxattr_out)) return -EIO;
        const struct fuse_getxattr_out *reply=fuse_reply(request);
        if (reply->size>FUSE_XATTR_LIMIT) return -E2BIG;
        *length=reply->size;
    } else {
        *length=request->reply_size;
        __builtin_memcpy(value,fuse_reply(request),*length);
    }
    return 0;
}

/** @brief Enumerate validated attribute names, enforcing trusted visibility.
 * @param context Mounted endpoint. @param node Held inode.
 * @param names Caller buffer. @param capacity Zero for a filtered size query.
 * @param length Receives the filtered byte count. @param include_trusted CAP_SYS_ADMIN.
 * @return Zero or negative errno, including ERANGE for a short output buffer. */
static int fuse_listxattr(void *context,const struct storage_node *node,void *names,
                          uint32_t capacity,uint32_t *length,bool include_trusted)
{
    const struct fuse_getxattr_in input={.size=FUSE_XATTR_LIMIT};
    struct fuse_request *request;
    int rc=fuse_call(context,FUSE_LISTXATTR,node->entry_id,&input,sizeof(input),NULL,0,
                     FUSE_XATTR_LIMIT,NULL,&request);
    if (rc) return rc==-ENOSYS ? -EOPNOTSUPP : rc;
    const char *data=fuse_reply(request);
    uint32_t total=0;
    for (uint32_t at=0; at<request->reply_size;) {
        uint32_t limit=request->reply_size-at;
        uint32_t size=0;
        while (size<limit && data[at+size]) ++size;
        if (!size || size==limit || size>255) return -EIO;
        ++size;
        if (include_trusted || size<=8 || __builtin_memcmp(data+at,"trusted.",8)) {
            if (capacity && size>capacity-total) return -ERANGE;
            if (capacity) __builtin_memcpy((char *)names+total,data+at,size);
            total+=size;
        }
        at+=size;
    }
    *length=total;
    return 0;
}

/** @brief Apply SETXATTR or REMOVEXATTR using the negotiated legacy layout.
 * @param context Mounted endpoint. @param node Held inode.
 * @param name Qualified attribute. @param value Optional input value.
 * @param length Input byte count. @param flags Linux XATTR flags.
 * @param remove True for removal. @return Zero or negative errno. */
static int fuse_setxattr(void *context,const struct storage_node *node,const char *name,
                         const void *value,uint32_t length,uint32_t flags,bool remove)
{
    struct fuse_request *request;
    uint32_t name_size=__builtin_strlen(name)+1;
    if (length>FUSE_XATTR_LIMIT || name_size>256) return -E2BIG;
    int rc;
    if (remove) {
        rc=fuse_call(context,FUSE_REMOVEXATTR,node->entry_id,name,name_size,NULL,0,0,NULL,&request);
    } else {
        const struct fuse_setxattr_in input={.size=length,.flags=flags};
        uint8_t wire[FUSE_COMPAT_SETXATTR_IN_SIZE+256];
        __builtin_memcpy(wire,&input,FUSE_COMPAT_SETXATTR_IN_SIZE);
        __builtin_memcpy(wire+FUSE_COMPAT_SETXATTR_IN_SIZE,name,name_size);
        rc=fuse_call(context,FUSE_SETXATTR,node->entry_id,wire,FUSE_COMPAT_SETXATTR_IN_SIZE+name_size,
                     value,length,0,NULL,&request);
    }
    return rc==-ENOSYS ? -EOPNOTSUPP : rc;
}

/** @brief Set or remove a POSIX ACL through the userspace filesystem.
 * @param context Mounted endpoint. @param node Held inode. @param name ACL name.
 * @param value Translated ACL or NULL. @param length Exact ACL size.
 * @param clear_setgid Whether the caller requires atomic setgid removal.
 * @return Zero or negative errno; legacy FUSE cannot clear setgid atomically. */
static int fuse_set_acl(void *context,const struct storage_node *node,const char *name,
                         const void *value,uint32_t length,bool clear_setgid)
{
    if (clear_setgid && length) {
        const struct fuse_getattr_in input={0};
        struct fuse_request *request;
        int rc=fuse_call(context,FUSE_GETATTR,node->entry_id,&input,sizeof(input),NULL,0,
                         sizeof(struct fuse_attr_out),NULL,&request);
        if (rc) return rc;
        if (request->reply_size!=sizeof(struct fuse_attr_out)) return -EIO;
        const struct fuse_attr_out *reply=fuse_reply(request);
        if (reply->attr.mode&02000) return -EOPNOTSUPP;
    }
    int rc=fuse_setxattr(context,node,name,value,length,0,!length);
    return !length && rc==-ENODATA ? 0 : rc;
}

const struct vfs_backend_ops fuse_backend={
    .lookup=fuse_lookup,.retain=fuse_retain,.release=fuse_release,.same_node=fuse_same_node,
    .destroy=fuse_destroy,.readlink=fuse_readlink,.mount_flags=fuse_mount_flags,
    .getattr=fuse_getattr,.access=fuse_access,.permissions=fuse_permissions,.statfs=fuse_statfs,
    .read=fuse_read,.write=fuse_write,.truncate=fuse_truncate,.utimens=fuse_utimens,
    .file_open=fuse_file_open,.file_close=fuse_file_close,.file_read=fuse_file_read,
    .file_write=fuse_file_write,.file_readdir=fuse_file_readdir,.file_sync=fuse_file_sync,
    .readdir_name=fuse_readdir_name,.sync=fuse_sync,.remount=fuse_remount,.create_node=fuse_create_node,
    .create_device=fuse_create_device,.remove_node=fuse_remove,.rename_node=fuse_rename,
    .rename_noreplace=fuse_rename_noreplace,.rename_exchange=fuse_rename_exchange,.link_node=fuse_link,
    .getxattr=fuse_getxattr,.listxattr=fuse_listxattr,.setxattr=fuse_setxattr,.set_acl=fuse_set_acl,
};
