/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/time.h>

struct fuse_writeback {
    struct fuse_writeback *next, *prev;
    struct fuse_connection *connection;
    struct fuse_inode *inode;
    struct path path;
    struct fuse_handle *handle;
    uint64_t retry_at;
    int error;
    bool pending;
};

static struct fuse_writeback *dirty_head, *dirty_tail;

/** @copydoc fuse_cache_node */
struct storage_node fuse_cache_node(const struct fuse_connection *connection,
                                    const struct fuse_inode *inode)
{
    return (struct storage_node){.type=RELIEFOS_FS_TYPE_FILE,.flags=STORAGE_NODE_FLAG_FUSE,
        .volume_id=connection->cache_id,.entry_id=inode->id,
        .inode_generation=(uint32_t)inode->generation,
        .mount_generation=(uint32_t)(inode->generation>>32)};
}

/** @copydoc fuse_mmap_check */
int fuse_mmap_check(const struct task_file *file,bool shared)
{
    if (!file->provider_file) return -EBADF;
    const struct fuse_handle *handle=file->provider_file->state;
    struct fuse_connection *connection=vfs_path_backend_context(&file->filp.f_path,&fuse_backend);
    if (!connection || connection->disconnected) return -ENOTCONN;
    if (shared && (handle->open_flags&FOPEN_DIRECT_IO)) return -ENODEV;
    return 0;
}

/** @brief Append a retained inode to the round-robin background list.
 * @param work Owned writeback state, currently unlinked.
 */
static void fuse_writeback_append(struct fuse_writeback *work)
{
    work->prev=dirty_tail;
    work->next=NULL;
    if (dirty_tail) dirty_tail->next=work;
    else dirty_head=work;
    dirty_tail=work;
}

/** @brief Unlink a live dirty inode without releasing backing references.
 * @param work Linked writeback state.
 */
static void fuse_writeback_unlink(struct fuse_writeback *work)
{
    if (work->prev) work->prev->next=work->next;
    else dirty_head=work->next;
    if (work->next) work->next->prev=work->prev;
    else dirty_tail=work->prev;
}

/** @brief Release a completed writeback's open handle, mount and inode.
 * @param work Linked state with no outstanding asynchronous write.
 */
static void fuse_writeback_drop(struct fuse_writeback *work)
{
    fuse_writeback_unlink(work);
    work->inode->writeback=NULL;
    fuse_handle_put(work->connection,work->inode->id,work->handle);
    fuse_inode_put(work->connection,work->inode);
    vfs_path_put(&work->path);
    kernel_free(work);
}

/** @copydoc fuse_mmap_dirty */
int fuse_mmap_dirty(const struct task_file *file)
{
    struct fuse_connection *connection=vfs_path_backend_context(&file->filp.f_path,&fuse_backend);
    if (!connection || connection->disconnected) return -ENOTCONN;
    if (vfs_path_mount_flags(&file->filp.f_path)&MS_RDONLY) return -EROFS;
    struct fuse_inode *inode=fuse_inode_get(connection,file->node.entry_id);
    if (!inode) return -ESTALE;
    if (inode->writeback) {
        fuse_inode_put(connection,inode);
        return 0;
    }
    struct fuse_writeback *work=kernel_malloc(sizeof(*work));
    if (!work) {
        fuse_inode_put(connection,inode);
        return -ENOMEM;
    }
    struct fuse_handle *handle=file->provider_file->state;
    ++handle->references;
    *work=(struct fuse_writeback){.connection=connection,.inode=inode,.handle=handle};
    vfs_path_get(&file->filp.f_path,&work->path);
    fuse_writeback_append(work);
    inode->writeback=work;
    return 0;
}

/** @copydoc fuse_cache_write_pending */
bool fuse_cache_write_pending(const struct fuse_inode *inode)
{ return inode->writeback && inode->writeback->pending; }

/** @copydoc fuse_cache_write_done */
void fuse_cache_write_done(const struct fuse_request *request)
{
    struct fuse_writeback *work=request->cache_write;
    const struct fuse_write_in *input=(const void *)(fuse_header(request)+1);
    const struct fuse_write_out *reply=fuse_reply(request);
    int error=request->result;
    if (!error && (request->reply_size!=sizeof(*reply) || reply->size!=input->size)) error=-EIO;
    /* Keep EAGAIN private to the transport wait path. The failed write is
     * recorded and eligible for retry, while a barrier reports an I/O error. */
    if (error==-EAGAIN) error=-EIO;
    page_cache_async_end(request->cache_page,!error);
    work->pending=false;
    if (!error || work->connection->disconnected) return;
    work->error=error;
    work->retry_at=time_ticks()+RELIEFNT_TICK_HZ;
    work->inode->writeback_error=error;
    ++work->inode->writeback_seq;
    work->connection->writeback_error=error;
    ++work->connection->writeback_seq;
}

/** @copydoc fuse_cache_complete_mutation */
void fuse_cache_complete_mutation(const struct fuse_request *request)
{
    const struct fuse_in_header *header=fuse_header(request);
    struct fuse_inode *inode=request->inode;
    if (request->result || !inode) return;
    struct storage_node key=fuse_cache_node(request->connection,inode);
    if (header->opcode==FUSE_WRITE && !request->cache_write) {
        const struct fuse_write_in *input=(const void *)(header+1);
        const struct fuse_write_out *reply=fuse_reply(request);
        if (request->reply_size!=sizeof(*reply) || !reply->size || reply->size>input->size)
            return;
        ++inode->cache_seq;
        uint64_t end=input->offset+reply->size;
        if (inode->size_known && end>inode->size) {
            page_cache_resize_node(&key,inode->size,end);
            if (input->offset>inode->size)
                page_cache_zero_range(&key,inode->size,input->offset-inode->size);
            inode->size=end;
        }
        page_cache_write_update(&key,input->offset,input+1,reply->size);
    } else if (header->opcode==FUSE_SETATTR) {
        const struct fuse_setattr_in *input=(const void *)(header+1);
        const struct fuse_attr_out *reply=fuse_reply(request);
        if (!(input->valid&FATTR_SIZE) || request->reply_size!=sizeof(*reply) ||
            reply->attr.size>INT64_MAX) return;
        ++inode->cache_seq;
        uint64_t old=inode->size_known ? inode->size : UINT64_MAX;
        uint64_t size=reply->attr.size;
        page_cache_resize_node(&key,old,size);
        if (size<old)
            sched_truncate_file_mappings(&key,size);
        else if (size>old)
            page_cache_zero_range(&key,old,size-old);
        inode->size=size;
        inode->size_known=true;
    }
}

/** @brief Write-protect aliases and enqueue the next matching dirty page.
 * @param work Linked retained backing state. @param start First requested byte.
 * @param end Exclusive end. @param caller Optional syscall allowed to hold the write lease.
 * @return One if a request was queued or is pending, zero when drained, or negative errno.
 */
static int fuse_writeback_step(struct fuse_writeback *work,uint64_t start,uint64_t end,
                               const struct task_struct *caller)
{
    if (work->pending) return 1;
    struct storage_node node=fuse_cache_node(work->connection,work->inode);
    if (fuse_check_media(work->connection) || work->connection->disconnected) {
        page_cache_forget_node(&node);
        fuse_writeback_drop(work);
        return 0;
    }
    if (work->inode->writing && (!caller || caller->fuse_writer!=work->inode)) return 1;
    if (work->error) {
        int error=work->error;
        if (!caller && time_ticks()<work->retry_at) return error;
        work->error=0;
    }
    struct page_cache_async_page page;
    while (page_cache_async_begin(&node,start,end,&page)) {
        syscall_mm_writeprotect_file(node.volume_id,&node,page.offset,page.offset+(page.length ? page.length : 1));
        if (!page.length) {
            page_cache_async_end(page.physical,true);
            continue;
        }
        const struct fuse_write_in input={.fh=work->handle->id,.offset=page.offset,.size=page.length,
            .write_flags=FUSE_WRITE_CACHE,
            .flags=work->handle->flags&~(LINUX_O_APPEND|LINUX_O_SYNC|LINUX_O_DIRECT)};
        int rc=fuse_send_cache_write(work->connection,node.entry_id,&input,page.physical,work);
        if (!rc) {
            work->pending=true;
            return 1;
        }
        page_cache_async_end(page.physical,false);
        return rc;
    }
    if (!start && end==UINT64_MAX) fuse_writeback_drop(work);
    return 0;
}

/** @copydoc fuse_flush_cache */
int fuse_flush_cache(struct fuse_connection *connection,const struct storage_node *node,
                     uint64_t start,uint64_t end)
{
    struct task_struct *task=sched_current_task();
    bool pending=false;
    for (struct fuse_writeback *work=dirty_head,*next; work; work=next) {
        next=work->next;
        if (work->connection!=connection || (node && work->inode->id!=node->entry_id)) continue;
        int rc=fuse_writeback_step(work,start,end,task);
        if (rc<0) return rc;
        pending|=rc>0;
    }
    return pending ? fuse_wait(task) : 0;
}

/** @copydoc fuse_writeback_run */
bool fuse_writeback_run(void)
{
    fuse_check_block_mounts();
    unsigned ran=0;
    bool busy=false;
    struct fuse_writeback *stop=dirty_tail;
    while (dirty_head && ran<16) {
        struct fuse_writeback *work=dirty_head;
        bool last=work==stop;
        fuse_writeback_unlink(work);
        fuse_writeback_append(work);
        int rc=fuse_writeback_step(work,0,UINT64_MAX,NULL);
        busy|=rc>0;
        ++ran;
        if (last) break;
    }
    return busy || (ran==16 && dirty_head!=NULL);
}
