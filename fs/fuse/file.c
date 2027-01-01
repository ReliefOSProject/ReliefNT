/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <reliefnt/syscall.h>
#include <reliefnt/heap.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>

/** @brief Queue the corresponding RELEASE or RELEASEDIR.
 * @param connection Borrowed endpoint. @param nodeid Held daemon node.
 * @param id Server's open handle. @param flags Original open flags.
 * @param directory True for a directory handle. */
static void fuse_release_handle(struct fuse_connection *connection,uint64_t nodeid,
                                 uint64_t id,uint32_t flags,bool directory)
{
    if (connection->disconnected) return;
    const struct fuse_release_in input={.fh=id,.flags=flags};
    if (fuse_send(connection,directory ? FUSE_RELEASEDIR : FUSE_RELEASE,nodeid,&input,sizeof(input),true))
        fuse_disconnect(connection,-ENOTCONN);
}

/** @brief Drop a local handle reference and queue final daemon release.
 * @param connection Borrowed endpoint. @param nodeid Held daemon node.
 * @param handle Owned local handle reference, consumed. */
void fuse_handle_put(struct fuse_connection *connection,uint64_t nodeid,struct fuse_handle *handle)
{
    if (--handle->references) return;
    if ((handle->flags&LINUX_O_ACCMODE)!=LINUX_O_RDONLY) --connection->open_writers;
    fuse_release_handle(connection,nodeid,handle->id,handle->flags,handle->directory);
    kernel_free(handle->directory_data);
    kernel_free(handle);
}

/** @brief Dispose of a successful OPEN even if its original caller was interrupted.
 * @param request Completed exchange; its handle reference is consumed. */
static void fuse_dispose_open(struct fuse_request *request)
{
    const struct fuse_in_header *header=fuse_header(request);
    if (request->pin) {
        fuse_handle_put(request->connection,header->nodeid,request->pin);
    } else if (!request->result && request->reply_size==sizeof(struct fuse_open_out)) {
        const struct fuse_open_out *reply=fuse_reply(request);
        const struct fuse_open_in *input=(const void *)(header+1);
        fuse_release_handle(request->connection,header->nodeid,reply->fh,input->flags,
                            header->opcode==FUSE_OPENDIR);
    }
}

/** @brief Capture a daemon handle in the invocation's retry state.
 * @param connection Borrowed endpoint. @param node Held vnode.
 * @param flags Authorized open flags. @param out Borrowed result, alive until syscall retirement.
 * @return Zero or negative errno with no handle published on failure. */
static int fuse_open_handle(struct fuse_connection *connection,const struct storage_node *node,
                            uint32_t flags,struct fuse_handle **out)
{
    bool directory=node->type==RELIEFOS_FS_TYPE_DIR;
    if (!directory && node->type!=RELIEFOS_FS_TYPE_FILE) return -EINVAL;
    const struct fuse_open_in input={.flags=flags&(LINUX_O_ACCMODE|LINUX_O_APPEND|LINUX_O_DIRECT|
        LINUX_O_LARGEFILE|LINUX_O_NONBLOCK|LINUX_O_SYNC|LINUX_O_NOATIME)};
    struct fuse_request *request;
    int rc=fuse_call(connection,directory ? FUSE_OPENDIR : FUSE_OPEN,node->entry_id,&input,sizeof(input),
                     NULL,0,sizeof(struct fuse_open_out),fuse_dispose_open,&request);
    if (rc) return rc;
    if (request->reply_size!=sizeof(struct fuse_open_out)) return -EIO;
    struct fuse_handle *handle=request->pin;
    if (!handle) {
        const struct fuse_open_out *reply=fuse_reply(request);
        handle=kernel_malloc(sizeof(*handle));
        if (!handle) return -ENOMEM;
        struct fuse_inode *inode=fuse_inode_get(connection,node->entry_id);
        *handle=(struct fuse_handle){.id=reply->fh,.references=1,.flags=input.flags,
            .open_flags=reply->open_flags,.directory=directory,
            .writeback_seen=inode ? inode->writeback_seq : 0};
        fuse_inode_put(connection,inode);
        request->pin=handle;
        if ((handle->flags&LINUX_O_ACCMODE)!=LINUX_O_RDONLY) ++connection->open_writers;
    }
    *out=handle;
    return 0;
}

/** @copydoc fuse_file_open */
int fuse_file_open(void *context,const struct storage_node *node,uint32_t flags,void **state)
{
    struct fuse_handle *handle;
    int rc=fuse_open_handle(context,node,flags,&handle);
    if (rc) return rc;
    ++handle->references;
    *state=handle;
    return 0;
}

/** @copydoc fuse_file_close */
void fuse_file_close(void *context,const struct storage_node *node,void *state)
{ fuse_handle_put(context,node->entry_id,state); }

/** @brief Release the OFD pin after FLUSH, including interrupted closes.
 * @param request Exchange whose optional OFD pin is consumed.
 */
static void fuse_dispose_flush(struct fuse_request *request)
{ task_file_put(request->pin); }

/** @copydoc fuse_file_flush */
int fuse_file_flush(struct task_file *file,uint64_t owner)
{
    const struct vfs_open_file *opened=file->provider_file;
    const struct fuse_handle *handle=opened->state;
    struct fuse_connection *connection=vfs_path_backend_context(&file->path_ref,&fuse_backend);
    struct fuse_inode *inode=fuse_inode_get(connection,file->node.entry_id);
    if (!inode) return -ESTALE;
    int rc=0;
    if (inode->flush_seen!=inode->writeback_seq) {
        inode->flush_seen=inode->writeback_seq;
        rc=inode->writeback_error;
    }
    fuse_inode_put(connection,inode);
    if (!rc) rc=fuse_flush_cache(connection,&file->node,0,UINT64_MAX);
    if (rc) return rc;

    const struct fuse_flush_in input={.fh=handle->id,.lock_owner=owner};
    struct fuse_request *request;
    rc=fuse_call(connection,FUSE_FLUSH,file->node.entry_id,&input,sizeof(input),NULL,0,0,
                 fuse_dispose_flush,&request);
    if (request) {
        if (request->wired) {
            if (!request->pin) request->pin=task_file_get(file);
        } else fuse_drop(request);
    }
    return rc==-ENOSYS ? 0 : rc;
}

/** @copydoc fuse_file_flush_implicit */
void fuse_file_flush_implicit(struct task_file *file,uint64_t owner)
{
    if (!file->notify_open || !file->provider_file || file->node.type!=RELIEFOS_FS_TYPE_FILE ||
        !(file->node.flags&STORAGE_NODE_FLAG_FUSE)) return;
    struct fuse_connection *connection=vfs_path_backend_context(&file->path_ref,&fuse_backend);
    const struct fuse_handle *handle=file->provider_file->state;
    const struct fuse_flush_in input={.fh=handle->id,.lock_owner=owner};
    if (connection && connection->initialized) fuse_send_flush(connection,file,&input,fuse_dispose_flush);
}

/** @copydoc fuse_file_io_limit */
uint32_t fuse_file_io_limit(const struct vfs_path *path,bool writing)
{
    const struct fuse_connection *connection=vfs_path_backend_context(path,&fuse_backend);
    if (!connection) return 0;
    return writing ? connection->write_size : connection->read_size;
}

/** @copydoc fuse_file_read */
int fuse_file_read(void *context,const struct storage_node *node,void *state,uint64_t offset,
                   void *buffer,uint32_t capacity,uint32_t *read,uint64_t mount_flags)
{
    (void)mount_flags;
    struct fuse_connection *connection=context;
    const struct fuse_handle *handle=state;
    *read=0;
    if (handle->directory) return -EISDIR;
    if (!capacity) return 0;
    if (capacity>connection->read_size) capacity=connection->read_size;
    const struct fuse_read_in input={.fh=handle->id,.offset=offset,.size=capacity,.flags=handle->flags};
    struct fuse_request *request;
    int rc=fuse_call(connection,FUSE_READ,node->entry_id,&input,sizeof(input),NULL,0,capacity,NULL,&request);
    if (rc) return rc;
    *read=request->reply_size;
    __builtin_memcpy(buffer,fuse_reply(request),*read);
    page_cache_read_overlay(node,offset,buffer,*read);
    const struct task *task=sched_current_task();
    if (!task->lookup_scope.armed || (task->lookup_scope.number!=LINUX_SYS_EXECVE &&
                                      task->lookup_scope.number!=LINUX_SYS_EXECVEAT))
        fuse_drop(request);
    return 0;
}

/** @copydoc fuse_read */
int fuse_read(void *context,const struct storage_node *node,uint64_t offset,
              void *buffer,uint32_t capacity,uint32_t *read,uint64_t mount_flags)
{
    struct fuse_handle *handle;
    int rc=fuse_open_handle(context,node,LINUX_O_RDONLY,&handle);
    return rc ? rc : fuse_file_read(context,node,handle,offset,buffer,capacity,read,mount_flags);
}

/** @copydoc fuse_file_write */
int fuse_file_write(void *context,struct storage_node *node,void *state,uint64_t offset,
                    const void *bytes,uint32_t length,uint32_t *written)
{
    struct fuse_connection *connection=context;
    const struct fuse_handle *handle=state;
    *written=0;
    if (handle->directory) return -EISDIR;
    if (!length) return 0;
    int locked=storage_inode_mutation_allowed(node);
    if (!locked) locked=fuse_inode_write_lock(connection,node);
    if (locked) return locked;
    if (length>connection->write_size) length=connection->write_size;
    const struct fuse_write_in input={.fh=handle->id,.offset=offset,.size=length,.flags=handle->flags};
    struct fuse_request *request;
    int rc=fuse_call(connection,FUSE_WRITE,node->entry_id,&input,sizeof(input),bytes,length,
                     sizeof(struct fuse_write_out),NULL,&request);
    if (rc) return rc;
    if (request->reply_size!=sizeof(struct fuse_write_out)) return -EIO;
    const struct fuse_write_out *reply=fuse_reply(request);
    if (reply->size>length) return -EIO;
    *written=reply->size;
    if (offset+*written>node->size) node->size=offset+*written;
    fuse_drop(request);
    return 0;
}

/** @copydoc fuse_write */
int fuse_write(void *context,struct storage_node *node,uint64_t offset,const void *bytes,
               uint32_t length,uint32_t *written)
{
    struct fuse_handle *handle;
    int rc=fuse_open_handle(context,node,LINUX_O_WRONLY,&handle);
    return rc ? rc : fuse_file_write(context,node,handle,offset,bytes,length,written);
}

/** @brief Fetch a batch of dirents starting at one daemon cookie.
 * @param connection Borrowed endpoint. @param node Held directory vnode.
 * @param handle Borrowed directory handle. @param cursor Cookie to resume.
 * @return One on nonempty reply, zero at EOF, or negative errno. */
static int fuse_fill_dir(struct fuse_connection *connection,const struct storage_node *node,
                         struct fuse_handle *handle,uint64_t cursor)
{
    uint32_t capacity=4096;
    if (capacity>connection->read_size) capacity=connection->read_size;
    const struct fuse_read_in input={.fh=handle->id,.offset=cursor,.size=capacity,.flags=handle->flags};
    struct fuse_request *request;
    int rc=fuse_call(connection,FUSE_READDIR,node->entry_id,&input,sizeof(input),NULL,0,capacity,NULL,&request);
    if (rc) return rc;
    if (!handle->directory_data && request->reply_size) {
        handle->directory_data=kernel_malloc(capacity);
        if (!handle->directory_data) return -ENOMEM;
    }
    handle->directory_cursor=cursor;
    handle->directory_position=0;
    handle->directory_size=request->reply_size;
    if (request->reply_size)
        __builtin_memcpy(handle->directory_data,fuse_reply(request),request->reply_size);
    fuse_drop(request);
    return handle->directory_size!=0;
}

/** @copydoc fuse_file_readdir */
int fuse_file_readdir(void *context,const struct storage_node *node,void *state,
                      uint64_t *cursor,char *name,struct linux_stat_abi *attributes)
{
    struct fuse_handle *handle=state;
    if (!handle->directory) return -ENOTDIR;
    if (handle->directory_cursor!=*cursor || handle->directory_position==handle->directory_size) {
        int rc=fuse_fill_dir(context,node,handle,*cursor);
        if (rc<=0) return rc;
    }
    uint32_t available=handle->directory_size-handle->directory_position;
    if (available<FUSE_NAME_OFFSET) return -EIO;
    const struct fuse_dirent *entry=(const void *)(handle->directory_data+handle->directory_position);
    if (!entry->namelen || entry->namelen>VFS_NAME_MAX ||
        FUSE_DIRENT_SIZE(entry)>available || *cursor==entry->off || entry->type>15) return -EIO;
    for (uint32_t i=0; i<entry->namelen; ++i)
        if (!entry->name[i] || entry->name[i]=='/') return -EIO;
    __builtin_memcpy(name,entry->name,entry->namelen);
    name[entry->namelen]=0;
    *attributes=(struct linux_stat_abi){.st_ino=entry->ino,.st_mode=entry->type<<12};
    *cursor=entry->off;
    handle->directory_cursor=entry->off;
    handle->directory_position+=FUSE_DIRENT_SIZE(entry);
    return 1;
}

/** @copydoc fuse_readdir_name */
int fuse_readdir_name(void *context,const struct storage_node *node,uint64_t *cursor,char *name,
                      size_t capacity,uint64_t mount_flags)
{
    (void)mount_flags;
    struct fuse_handle *handle;
    int rc=fuse_open_handle(context,node,LINUX_O_RDONLY,&handle);
    if (rc) return rc;
    char component[VFS_NAME_MAX+1];
    struct linux_stat_abi attributes;
    uint64_t next=*cursor;
    rc=fuse_file_readdir(context,node,handle,&next,component,&attributes);
    if (rc<=0) return rc;
    size_t size=__builtin_strlen(component)+1;
    if (size>capacity) return -ENAMETOOLONG;
    __builtin_memcpy(name,component,size);
    *cursor=next;
    return rc;
}

/** @brief Issue the daemon's persistence barrier after mapped data writeback.
 * @param connection Mounted endpoint. @param node Shared file identity.
 * @param handle Held protocol handle. @param data_only True for fdatasync.
 * @return Zero or negative errno, including an internal retry.
 */
static int fuse_sync_handle(struct fuse_connection *connection,const struct storage_node *node,
                            const struct fuse_handle *handle,bool data_only)
{
    if (fuse_check_media(connection)) return -ENODEV;
    if (connection->disconnected) return -ENOTCONN;
    if (connection->flags&MS_RDONLY) return 0;
    const struct fuse_fsync_in input={.fh=handle->id,.fsync_flags=data_only ? 1u : 0u};
    struct fuse_request *request;
    int rc=fuse_call(connection,handle->directory ? FUSE_FSYNCDIR : FUSE_FSYNC,node->entry_id,
                     &input,sizeof(input),NULL,0,0,NULL,&request);
    if (rc==-ENOSYS)
        return connection->block.device ? block_device_flush(&connection->block) : 0;
    return rc;
}

/** @brief Consume the inode's close error and check this OFD's writeback cursor.
 * @param connection Mounted endpoint. @param node Held inode.
 * @param handle OFD with a private error cursor. @return Zero or saved errno.
 */
static int fuse_open_write_error(struct fuse_connection *connection,const struct storage_node *node,
                                 struct fuse_handle *handle)
{
    struct fuse_inode *inode=fuse_inode_get(connection,node->entry_id);
    if (!inode) return -ESTALE;
    /* Like Linux file_check_and_advance_wb_err(), a file sync clears the
     * inode error read by FLUSH while other OFDs keep their own cursors. */
    inode->flush_seen=inode->writeback_seq;
    int rc=0;
    if (inode->writeback_seq!=handle->writeback_seen) {
        handle->writeback_seen=inode->writeback_seq;
        rc=inode->writeback_error;
    }
    fuse_inode_put(connection,inode);
    return rc;
}

/** @brief Drain mapped writes and then request a daemon persistence barrier.
 * @param connection Mounted endpoint. @param node Held inode. @param handle Held OFD.
 * @param start First byte. @param end Exclusive end. @param data_only Data-only barrier.
 * @return Zero or negative error, including an internal retry.
 */
static int fuse_sync_range(struct fuse_connection *connection,const struct storage_node *node,
                           struct fuse_handle *handle,uint64_t start,uint64_t end,bool data_only)
{
    int rc=fuse_open_write_error(connection,node,handle);
    if (!rc) rc=fuse_flush_cache(connection,node,start,end);
    return rc ? rc : fuse_sync_handle(connection,node,handle,data_only);
}

/** @copydoc fuse_file_sync */
int fuse_file_sync(void *context,const struct storage_node *node,void *state,bool data_only)
{ return fuse_sync_range(context,node,state,0,UINT64_MAX,data_only); }

/** @copydoc fuse_mmap_sync */
int fuse_mmap_sync(const struct task_file *file,uint64_t start,uint64_t end)
{
    if (!file || !file->provider_file) return -EBADF;
    struct fuse_connection *connection=vfs_path_backend_context(&file->path_ref,&fuse_backend);
    return connection ? fuse_sync_range(connection,&file->node,file->provider_file->state,start,end,false)
        : -ESTALE;
}

/** @copydoc fuse_sync */
int fuse_sync(void *context,const struct storage_node *node,bool filesystem,bool data_only)
{
    struct fuse_connection *connection=context;
    bool media_gone=fuse_check_media(connection);
    if (filesystem) {
        if (!connection->disconnected && connection->writeback_seq!=connection->sync_seen) {
            connection->sync_seen=connection->writeback_seq;
            return connection->writeback_error;
        }
        int rc=fuse_flush_cache(connection,NULL,0,UINT64_MAX);
        if (rc) return rc;
    }
    if (media_gone) return -ENODEV;
    if (connection->disconnected) return -ENOTCONN;
    if (connection->flags&MS_RDONLY) return 0;
    struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR,.entry_id=FUSE_ROOT_ID,.flags=STORAGE_NODE_FLAG_FUSE};
    if (filesystem) node=&root;
    struct fuse_handle *handle;
    int rc=fuse_open_handle(connection,node,LINUX_O_RDONLY,&handle);
    if (!rc) rc=filesystem ? fuse_sync_handle(connection,node,handle,data_only) :
        fuse_file_sync(connection,node,handle,data_only);
    return rc;
}
