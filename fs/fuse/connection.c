/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include "internal.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <linux/poll.h>
#include <linux/futex.h>
#include <reliefnt/heap.h>
#include <reliefnt/mm.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>

#define FUSE_CONNECTION_BUFFER_LIMIT (8u * 1024 * 1024)

static struct kernel_wait_queue fuse_clients = {.lock = __RAW_SPIN_LOCK_UNLOCKED(lock)};
static uint64_t fuse_generation;

/** @copydoc fuse_connection_new */
struct fuse_connection *fuse_connection_new(void)
{
    struct fuse_connection *connection=kernel_malloc(sizeof(*connection));
    if (!connection) return NULL;
    *connection=(struct fuse_connection){.references=1,.read_size=FUSE_IO_LIMIT};
    connection->tail=&connection->requests;
    kernel_wait_queue_init(&connection->readers);
    return connection;
}

/** @copydoc fuse_connection_get */
void fuse_connection_get(struct fuse_connection *connection)
{ ++connection->references; }

/** @copydoc fuse_connection_put */
void fuse_connection_put(struct fuse_connection *connection)
{
    if (connection && !--connection->references) kernel_free(connection);
}

/** @brief Publish a state change after updating any queue or connection flags. */
static void fuse_wake_clients(void)
{
    ++fuse_generation;
    kernel_wait_queue_wake_all(&fuse_clients);
}

/** @brief Retire the exclusive write lease and unblock competing writers.
 * @param connection Borrowed live endpoint. @param inode Owned lease pin. */
static void fuse_release_writer(struct fuse_connection *connection,struct fuse_inode *inode)
{
    inode->writing=false;
    fuse_inode_put(connection,inode);
    fuse_connection_put(connection);
    fuse_wake_clients();
}

/** @brief Wake device readers and poll watchers after queue publication.
 * @param connection Execution-owned connection. */
static void fuse_wake_daemon(struct fuse_connection *connection)
{
    kernel_wait_queue_wake_all(&connection->readers);
    kernel_poll_readiness_notify();
    kernel_poll_fallback_notify();
}

/** @brief Queue one interrupt after the original request reaches the daemon.
 * @param request Borrowed live exchange under execution ownership. */
static void fuse_interrupt_request(struct fuse_request *request)
{
    if (request->interrupted || request->connection->no_interrupt) return;
    request->interrupted=true;
    if (request->delivered) {
        request->interrupt_pending=true;
        fuse_wake_daemon(request->connection);
    }
}

/** @brief Enable one execution-owned request attempt after removing an old wait.
 * @param task Current task, nullable. */
static void fuse_begin(struct task_struct *task)
{
    if (!task) return;
    task->fuse_syscall_active=true;
    task->fuse_waiting=false;
    task->fuse_daemon_eagain=false;
    kernel_wait_queue_remove(&fuse_clients,task);
}

/** @copydoc fuse_syscall_begin */
void fuse_syscall_begin(struct task_struct *task)
{
    if (task && task->fuse_fault_active) fuse_task_cancel(task);
    fuse_begin(task);
}

/** @copydoc fuse_syscall_end */
bool fuse_syscall_end(struct task_struct *task,bool retry)
{
    if (!task) return false;
    task->fuse_syscall_active=false;
    if (!retry || !task->fuse_waiting) return false;
    if (task->fuse_generation != fuse_generation) return true;
    return !kernel_wait_queue_sleep_current_until(&fuse_clients,0);
}

/** @copydoc fuse_defer_caught_signal */
bool fuse_defer_caught_signal(struct task_struct *task)
{
    if (!task->restart_syscall || !task->fuse_waiting || !task->fuse_requests) return false;
    for (struct fuse_request *request=task->fuse_requests; request; request=request->task_next)
        if (request->wired) fuse_interrupt_request(request);
    /* The reply can complete before this task next runs. Consume it through
     * the parked syscall before entering a handler that could replay I/O. */
    return true;
}

/** @copydoc fuse_fault_begin */
void fuse_fault_begin(struct task_struct *task,uint64_t address,uint64_t ip)
{
    if (!task) return;
    if (!task->fuse_fault_active || task->fuse_fault_address!=address || task->fuse_fault_ip!=ip)
        fuse_task_cancel(task);
    task->fuse_fault_address=address;
    task->fuse_fault_ip=ip;
    task->fuse_fault_active=true;
    fuse_begin(task);
}

/** @copydoc fuse_fault_end */
bool fuse_fault_end(struct task_struct *task,bool retry)
{
    if (fuse_syscall_end(task,retry)) return true;
    fuse_task_cancel(task);
    return false;
}

/** @copydoc fuse_wait */
int fuse_wait(struct task_struct *task)
{
    if (!task || !task->fuse_syscall_active) return -EIO;
    task->fuse_daemon_eagain=false;
    task->fuse_waiting=true;
    task->fuse_generation=fuse_generation;
    return -EAGAIN;
}

/** @copydoc fuse_daemon_replied_eagain */
bool fuse_daemon_replied_eagain(const struct task_struct *task)
{
    return task && task->fuse_daemon_eagain;
}

/** @brief Free a completed exchange and return its quota and connection pin.
 * @param request Owned exchange with no wire or task links. */
static void fuse_free_request(struct fuse_request *request)
{
    struct fuse_connection *connection=request->connection;
    connection->buffered-=sizeof(*request)+request->reply_offset+request->reply_capacity;
    if (request->dispose) request->dispose(request);
    if (request->writer) fuse_release_writer(connection,request->writer);
    fuse_inode_put(connection,request->inode);
    kernel_free(request);
    fuse_connection_put(connection);
}

/** @brief Unlink wire ownership while preserving an interested caller's reply.
 * @param request Borrowed wired exchange. */
static void fuse_unwire(struct fuse_request *request)
{
    struct fuse_connection *connection=request->connection;
    struct fuse_request **link=&connection->requests;
    while (*link != request) link=&(*link)->wire_next;
    *link=request->wire_next;
    if (!*link) connection->tail=link;
    request->wire_next=NULL;
    request->wired=false;
}

/** @brief Retire or publish one terminal wire result.
 * @param request Borrowed wired exchange. @param result Zero or a negative errno. */
static void fuse_finish(struct fuse_request *request,int result)
{
    fuse_unwire(request);
    request->result=result;
    if (request->cache_write) fuse_cache_write_done(request);
    else fuse_cache_complete_mutation(request);
    if (request->cache_write || request->task_owned) fuse_wake_clients();
    if (!request->task_owned) fuse_free_request(request);
}

/** @copydoc fuse_disconnect */
void fuse_disconnect(struct fuse_connection *connection,int error)
{
    if (connection->disconnected) return;
    connection->disconnected=true;
    while (connection->requests) fuse_finish(connection->requests,error);
    if (connection->retired) fuse_unclaim_block(connection);
    fuse_wake_clients();
    fuse_wake_daemon(connection);
}

/** @brief Allocate and publish a bounded immutable wire frame.
 * @param connection Borrowed live endpoint. @param opcode Linux FUSE opcode.
 * @param nodeid Daemon inode ID. @param input First input extent.
 * @param size First extent byte count. @param extra Optional second extent.
 * @param extra_size Second extent byte count. @param capacity Maximum reply payload.
 * @param reply True if a reply is expected. @param out Required exchange result.
 * @return Zero or a negative connection, overflow, or resource error. */
static int fuse_publish(struct fuse_connection *connection,uint32_t opcode,uint64_t nodeid,
                        const void *input,uint32_t size,const void *extra,uint32_t extra_size,
                        uint32_t capacity,bool reply,struct fuse_request **out)
{
    if (connection->disconnected) return -ENOTCONN;
    if (size > FUSE_PACKET_LIMIT-sizeof(struct fuse_in_header) ||
        extra_size > FUSE_PACKET_LIMIT-sizeof(struct fuse_in_header)-size ||
        capacity > FUSE_PACKET_LIMIT-sizeof(struct fuse_out_header)) return -E2BIG;
    if (connection->unique>UINT64_MAX-2) return -EOVERFLOW;
    uint32_t frame_size=sizeof(struct fuse_in_header)+size+extra_size;
    uint32_t reply_offset=(frame_size+7u)&~7u;
    uint32_t bytes=sizeof(struct fuse_request)+reply_offset+capacity;
    if (bytes>FUSE_CONNECTION_BUFFER_LIMIT-connection->buffered) return -ENOMEM;
    struct fuse_request *request=kernel_malloc(bytes);
    if (!request) return -ENOMEM;
    struct task_struct *task=sched_current_task();
    connection->unique+=2;
    struct fuse_in_header header={.len=frame_size,.opcode=opcode,.unique=connection->unique,
        .nodeid=nodeid,.uid=task ? task->fsuid : 0,.gid=task ? task->fsgid : 0,
        .pid=task ? task->pid : 0};
    *request=(struct fuse_request){.connection=connection,.frame_size=frame_size,
        .reply_offset=reply_offset,.reply_capacity=capacity,.wired=true,.expects_reply=reply};
    __builtin_memcpy(request->bytes,&header,sizeof(header));
    if (size) __builtin_memcpy(request->bytes+sizeof(header),input,size);
    if (extra_size) __builtin_memcpy(request->bytes+sizeof(header)+size,extra,extra_size);
    connection->buffered+=bytes;
    fuse_connection_get(connection);
    *connection->tail=request;
    connection->tail=&request->wire_next;
    *out=request;
    fuse_wake_daemon(connection);
    return 0;
}

/** @brief Check whether this access syscall uses real filesystem credentials.
 * @param task Borrowed caller with its original syscall operands.
 * @return True for access and faccessat without AT_EACCESS. */
static bool fuse_real_ids(const struct task_struct *task)
{
    const struct task_lookup_scope *scope=&task->lookup_scope;
    return scope->armed && (scope->number==LINUX_SYS_ACCESS || scope->number==LINUX_SYS_FACCESSAT ||
        (scope->number==LINUX_SYS_FACCESSAT2 && !(scope->args[3]&LINUX_AT_EACCESS)));
}

/** @copydoc fuse_call */
int fuse_call(struct fuse_connection *connection,uint32_t opcode,uint64_t nodeid,
              const void *input,uint32_t size,const void *extra,uint32_t extra_size,
              uint32_t capacity,void (*dispose)(struct fuse_request *),struct fuse_request **out)
{
    struct task_struct *task=sched_current_task();
    *out=NULL;
    if (!task || !task->fuse_syscall_active) return -EIO;
    if (fuse_check_media(connection)) return -ENODEV;
    if (opcode!=FUSE_FLUSH && !fuse_allowed(connection,task)) return -EACCES;
    for (struct fuse_request *request=task->fuse_requests,*next; request; request=next) {
        next=request->task_next;
        const struct fuse_in_header *header=fuse_header(request);
        if (request->connection!=connection || header->opcode!=opcode || header->nodeid!=nodeid ||
            request->reply_capacity!=capacity || header->len-sizeof(*header)!=size+extra_size) continue;
        const uint8_t *data=request->bytes+sizeof(*header);
        if ((size && __builtin_memcmp(data,input,size)) ||
            (extra_size && __builtin_memcmp(data+size,extra,extra_size))) continue;
        if (request->wired) {
            *out=request;
            return fuse_wait(task);
        }
        if ((opcode==FUSE_GETATTR || opcode==FUSE_READ) && request->inode &&
            request->cache_seq!=request->inode->cache_seq) {
            fuse_drop(request);
            continue;
        }
        if (request->result==-EAGAIN) task->fuse_daemon_eagain=true;
        *out=request;
        return request->result;
    }
    if (connection->disconnected) return -ENOTCONN;
    if (!connection->initialized) return fuse_wait(task);
    struct fuse_request *request;
    int rc=fuse_publish(connection,opcode,nodeid,input,size,extra,extra_size,capacity,true,&request);
    if (rc) return rc;
    if (fuse_real_ids(task)) {
        struct fuse_in_header *header=(void *)request->bytes;
        header->uid=task->uid;
        header->gid=task->gid;
    }
    request->dispose=dispose;
    request->inode=fuse_inode_get(connection,nodeid);
    if (request->inode) request->cache_seq=request->inode->cache_seq;
    request->task_owned=true;
    request->task_next=task->fuse_requests;
    task->fuse_requests=request;
    *out=request;
    return fuse_wait(task);
}

/** @copydoc fuse_drop */
void fuse_drop(struct fuse_request *request)
{
    struct task_struct *task=sched_current_task();
    struct fuse_request **link=&task->fuse_requests;
    while (*link!=request) link=&(*link)->task_next;
    *link=request->task_next;
    request->task_owned=false;
    fuse_free_request(request);
}

/** @copydoc fuse_task_cancel */
void fuse_task_cancel(struct task_struct *task)
{
    if (!task) return;
    struct fuse_request *request=task->fuse_requests;
    task->fuse_requests=NULL;
    task->fuse_waiting=false;
    task->fuse_fault_active=false;
    if (task->fuse_unmount) {
        fuse_connection_put(task->fuse_unmount);
        task->fuse_unmount=NULL;
    }
    while (request) {
        struct fuse_request *next=request->task_next;
        request->task_owned=false;
        request->task_next=NULL;
        if (!request->wired) fuse_free_request(request);
        else if (!request->delivered) fuse_finish(request,-EINTR);
        else {
            if (task->fuse_writer && request->inode==task->fuse_writer &&
                request->connection==task->fuse_writer_connection) {
                uint32_t opcode=fuse_header(request)->opcode;
                if (opcode==FUSE_WRITE || opcode==FUSE_SETATTR || opcode==FUSE_FALLOCATE) {
                    request->writer=task->fuse_writer;
                    task->fuse_writer=NULL;
                    task->fuse_writer_connection=NULL;
                }
            }
            fuse_interrupt_request(request);
        }
        request=next;
    }
    if (task->fuse_writer) {
        struct fuse_connection *connection=task->fuse_writer_connection;
        struct fuse_inode *inode=task->fuse_writer;
        task->fuse_writer=NULL;
        task->fuse_writer_connection=NULL;
        fuse_release_writer(connection,inode);
    }
}

/** @copydoc fuse_inode_write_lock */
int fuse_inode_write_lock(struct fuse_connection *connection,const struct storage_node *node)
{
    struct task_struct *task=sched_current_task();
    if (!task || !task->fuse_syscall_active) return -EIO;
    if (connection->disconnected) return -ENOTCONN;
    if (task->fuse_writer)
        return task->fuse_writer_connection==connection && task->fuse_writer->id==node->entry_id
            ? 0 : -EBUSY;
    struct fuse_inode *inode=fuse_inode_get(connection,node->entry_id);
    if (!inode) return -ESTALE;
    if (inode->writing || fuse_cache_write_pending(inode)) {
        fuse_inode_put(connection,inode);
        return fuse_wait(task);
    }
    inode->writing=true;
    fuse_connection_get(connection);
    task->fuse_writer=inode;
    task->fuse_writer_connection=connection;
    return 0;
}

/** @copydoc fuse_file_write_lock */
int fuse_file_write_lock(const struct path *path)
{
    struct fuse_connection *connection=vfs_path_backend_context(path,&fuse_backend);
    return connection ? fuse_inode_write_lock(connection,vfs_path_node(path)) : -EINVAL;
}

/** @copydoc fuse_send */
int fuse_send(struct fuse_connection *connection,uint32_t opcode,uint64_t nodeid,
              const void *input,uint32_t size,bool reply)
{
    struct fuse_request *request;
    uint32_t capacity=opcode==FUSE_INIT ? sizeof(struct fuse_init_out) : 0;
    return fuse_publish(connection,opcode,nodeid,input,size,NULL,0,capacity,reply,&request);
}

/** @copydoc fuse_send_flush */
void fuse_send_flush(struct fuse_connection *connection,struct task_file *file,
                     const struct fuse_flush_in *input,void (*dispose)(struct fuse_request *))
{
    struct fuse_request *request;
    int rc=fuse_publish(connection,FUSE_FLUSH,file->node.entry_id,input,sizeof(*input),
                        NULL,0,0,true,&request);
    if (!rc) {
        request->pin=task_file_get(file);
        request->dispose=dispose;
    }
}

/** @copydoc fuse_send_cache_write */
int fuse_send_cache_write(struct fuse_connection *connection,uint64_t nodeid,
                          const struct fuse_write_in *input,uint64_t physical,
                          struct fuse_writeback *writeback)
{
    struct fuse_request *request;
    int rc=fuse_publish(connection,FUSE_WRITE,nodeid,input,sizeof(*input),
                        mm_phys_to_virt(physical),input->size,sizeof(struct fuse_write_out),true,&request);
    if (!rc) {
        request->cache_write=writeback;
        request->cache_page=physical;
        struct fuse_in_header *header=(void *)request->bytes;
        header->uid=header->gid=header->pid=0;
    }
    return rc;
}

/** @copydoc fuse_next_request */
struct fuse_request *fuse_next_request(struct fuse_connection *connection)
{
    if (!connection->no_interrupt)
        for (struct fuse_request *request=connection->requests; request; request=request->wire_next)
            if (request->interrupt_pending) return request;
    for (struct fuse_request *request=connection->requests; request; request=request->wire_next)
        if (!request->delivered) return request;
    return NULL;
}

/** @copydoc fuse_delivered */
void fuse_delivered(struct fuse_request *request)
{
    if (!request->expects_reply) {
        fuse_finish(request,0);
        return;
    }
    request->delivered=true;
    if (request->interrupted && !request->connection->no_interrupt) {
        request->interrupt_pending=true;
        fuse_wake_daemon(request->connection);
    }
}

/** @copydoc fuse_delivery_failed */
void fuse_delivery_failed(struct fuse_request *request,int error)
{
    struct fuse_connection *connection=request->connection;
    uint32_t opcode=fuse_header(request)->opcode;
    fuse_finish(request,error);
    if (opcode==FUSE_INIT || opcode==FUSE_DESTROY) fuse_disconnect(connection,error);
}

/** @brief Apply or reject the daemon's INIT reply.
 * @param connection Live endpoint. @param result Reply transport status.
 * @param data Aligned reply payload. @param size Available payload size. */
static void fuse_init_reply(struct fuse_connection *connection,int result,const void *data,uint32_t size)
{
    if (result || size<FUSE_COMPAT_22_INIT_OUT_SIZE) {
        fuse_disconnect(connection,-EPROTO);
        return;
    }
    const struct fuse_init_out *init=data;
    if (init->major!=FUSE_KERNEL_VERSION || init->minor<FUSE_MINIMUM_MINOR) {
        fuse_disconnect(connection,-EPROTO);
        return;
    }
    connection->minor=init->minor<FUSE_PROTOCOL_MINOR ? init->minor : FUSE_PROTOCOL_MINOR;
    connection->features=init->flags&FUSE_BIG_WRITES;
    uint32_t limit=connection->features&FUSE_BIG_WRITES ? FUSE_IO_LIMIT : FUSE_MIN_IO_SIZE;
    uint32_t max_write=init->max_write<FUSE_MIN_IO_SIZE ? FUSE_MIN_IO_SIZE : init->max_write;
    connection->write_size=max_write<limit ? max_write : limit;
    connection->initialized=true;
    fuse_wake_clients();
}

/** @brief Dispatch an unsolicited message from this connection's daemon.
 * @param connection Live endpoint under execution ownership.
 * @param header Validated frame header followed by its full notification payload.
 * @return Frame length on success or a negative protocol or inode error.
 */
static int fuse_notify(struct fuse_connection *connection,const struct fuse_out_header *header)
{
    if (!connection->initialized) return -ENOTCONN;
    if (header->error!=FUSE_NOTIFY_INVAL_INODE ||
        header->len!=sizeof(*header)+sizeof(struct fuse_notify_inval_inode_out))
        return -EINVAL;
    int rc=fuse_invalidate_inode(connection,(const void *)(header+1));
    return rc ? rc : (int)header->len;
}

/** @copydoc fuse_receive */
int fuse_receive(struct fuse_connection *connection,const void *message,uint32_t length)
{
    if (connection->disconnected) return -ENODEV;
    if (length<sizeof(struct fuse_out_header)) return -EINVAL;
    const struct fuse_out_header *header=message;
    if (header->len!=length) return -EINVAL;
    if (!header->unique) return fuse_notify(connection,header);
    if (header->error>0 || header->error<=-4096) return -EINVAL;
    uint64_t unique=header->unique&~FUSE_INTERRUPT_ID;
    struct fuse_request *request=connection->requests;
    while (request && fuse_header(request)->unique!=unique) request=request->wire_next;
    if (!request || !request->delivered) return -ENOENT;
    if (header->unique&FUSE_INTERRUPT_ID) {
        if (!request->interrupt_sent) return -ENOENT;
        if (length!=sizeof(*header)) return -EINVAL;
        request->interrupt_sent=false;
        if (header->error==-ENOSYS) connection->no_interrupt=true;
        else if (header->error==-EAGAIN && !connection->no_interrupt) {
            request->interrupt_pending=true;
            fuse_wake_daemon(connection);
        }
        return (int)length;
    }
    uint32_t opcode=fuse_header(request)->opcode;
    uint32_t size=length-sizeof(*header);
    const void *data=header+1;
    bool invalid=size>request->reply_capacity || (header->error && size);
    if (!invalid && size) __builtin_memcpy(request->bytes+request->reply_offset,data,size);
    request->reply_size=invalid ? 0 : size;
    int result=invalid ? -EIO : header->error;
    fuse_finish(request,result);
    if (opcode==FUSE_INIT) fuse_init_reply(connection,result,data,size);
    if (opcode==FUSE_DESTROY) fuse_disconnect(connection,-ENOTCONN);
    return invalid ? -EINVAL : (int)length;
}

/** @copydoc fuse_start */
int fuse_start(struct fuse_connection *connection)
{
    const struct fuse_init_in input={.major=FUSE_KERNEL_VERSION,.minor=FUSE_PROTOCOL_MINOR,
        .flags=FUSE_BIG_WRITES};
    return fuse_send(connection,FUSE_INIT,0,&input,offsetof(struct fuse_init_in,flags2),true);
}
