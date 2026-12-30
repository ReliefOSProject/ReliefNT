/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/swap.h>
#include <reliefnt/file_limits.h>
#include <reliefnt/fuse.h>
#include <reliefnt/pipe.h>
#include <linux/gfp.h>
#include <linux/splice.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/netlink.h>
#include <reliefnt/fsnotify_vfs.h>
#include <linux/inotify.h>

/* One original invocation owns both OFDs and any bytes read before a queue
 * wait. Filesystem callbacks are synchronous for this kernel staging buffer;
 * stream/provider EAGAIN still preserves the buffer and descriptor identity. */
struct task_transfer_state {
    struct task_file *input,*output;
    uint64_t args[6],number,input_user,output_user;
    uint64_t input_position,output_position,count,total;
    uint32_t buffered,consumed;
    bool range,locked,prepared,waiting_io,done;
    bool pipe_call, vectors_captured, notified;
    uint32_t flags, vector_count, vector_index;
    uint64_t vector_offset;
    struct iovec *vectors;
    struct page *page;
    uint8_t pipe_offsets;
#ifdef CONFIG_SWAP
    uint8_t offsets_captured,publish_index;
    bool sync_done;
#endif
    int error;
    /* Only staging-copy calls allocate this payload. Page transfers retain
     * their page owners directly and allocate the fixed metadata alone. */
    uint8_t bytes[];
};

/** @brief Emit splice-family inode events once for accepted progress.
 * @param state Retained transfer under execution ownership.
 * Completion, interruption and cancellation share notification ownership. Tee
 * reports input access before output modification, as required by its Linux path.
 */
static void transfer_notify(struct task_transfer_state *state)
{
    if (!state->pipe_call || !state->total || state->notified) return;
    state->notified = true;
    if (!vfs_notify_event) return;
    if (state->number == LINUX_SYS_TEE) {
        vfs_notify_event(&state->input->filp.f_path, IN_ACCESS);
        vfs_notify_event(&state->output->filp.f_path, IN_MODIFY);
        return;
    }
    if (state->output) vfs_notify_event(&state->output->filp.f_path, IN_MODIFY);
    if (state->input) vfs_notify_event(&state->input->filp.f_path, IN_ACCESS);
}

/** @brief Release a suspended copy's kernel buffer and original descriptors.
 * @param task Execution-owned caller, nullable.
 * Detaches state and unlinks any wait record before draining I/O and final
 * OFD puts. Offset reservations are
 * released only when owned by this task; both references retire independently
 * even when they name the same OFD. No scheduler/graph/module lock spans I/O.
 */
void task_transfer_cancel(struct task_struct *task)
{
    if(!task || !task->transfer_io)return;
    struct task_transfer_state *state=task->transfer_io;task->transfer_io=NULL;
    if(task->waiting_queue)kernel_wait_queue_remove(task->waiting_queue,task);
    if(state->waiting_io)storage_drain_task_io(task->pid);
    transfer_notify(state);
    if (state->pipe_call) {
        task_pipe_unreserve(state->input, false, task->pid);
        task_pipe_unreserve(state->output, true, task->pid);
        if (state->page) put_page(state->page);
    }
    if(state->locked) {
        if(state->input && state->input->io_owner==task->pid)state->input->io_owner=0;
        if(state->output && state->output->io_owner==task->pid)state->output->io_owner=0;
    }
    kernel_free(state->vectors);
    task_file_put(state->input);task_file_put(state->output);kernel_free(state);
}

/** @brief Retire a different invocation before descriptor admission can reuse it.
 * @param task Current execution-owned task, nullable.
 * @param frame Borrowed syscall registers, nullable.
 * Matching meaningful argument registers keep original OFDs and copied offset
 * inputs. No allocation; common retirement may drain old I/O without locks.
 */
void task_transfer_enter(struct task_struct *task,const struct trap_frame *frame)
{
    if(!task || !frame || !task->transfer_io || frame->rax==LINUX_SYS_RT_SIGRETURN)return;
    const struct task_transfer_state *state=task->transfer_io;
    uint64_t args[]={frame->rdi,frame->rsi,frame->rdx,frame->r10,
        state->range || state->number==LINUX_SYS_SPLICE ? frame->r8 : 0,
        state->range || state->number==LINUX_SYS_SPLICE ? frame->r9 : 0};
    if(state->number!=frame->rax || __builtin_memcmp(state->args,args,sizeof(args)))
        task_release_syscall_file(task);
}

/** @brief Capture an explicit offset once before the first retryable operation.
 * @param address User signed-off_t input/output pointer, or zero for OFD offset.
 * @param position Receives the checked nonnegative value for nonzero address.
 * @return Zero or negative EFAULT/EINVAL. Execution-owned usercopy may fault;
 * no filesystem/module/graph lock is held and no pointer is retained as data.
 */
static int transfer_offset(struct task_struct *task,uint64_t address,uint64_t *position)
{
    if(!address)return 0;
#ifdef CONFIG_SWAP
    int prep=swap_prepare_user_range(task,address,sizeof(int64_t),true);
    if(prep==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
    if(prep<0)return -EFAULT;
#else
    (void)task;
#endif
    if(!user_range_ok(address,sizeof(int64_t)) || !user_range_writable(address,sizeof(int64_t)))return -EFAULT;
    int64_t value=*(const int64_t *)(uintptr_t)address;
    if(value<0)return -EINVAL;
    *position=(uint64_t)value;return 0;
}

/** @brief Own both canonical descriptors and immutable syscall offset inputs.
 * @param task Current execution-owned task, required.
 * @param range Select copy_file_range rather than sendfile.
 * @param args Six kernel-owned native argument values, required.
 * @return Zero or negative fd/access/type/allocation/input errno. Failure
 * retires every acquired pin; no provider callback runs before both OFDs are
 * retained. Namespace handles are not sendfile sources, even for count zero.
 * Matching retries use original objects after close/fd reuse.
 */
static int transfer_begin(struct task_struct *task,bool range,const uint64_t args[6])
{
    uint64_t number=range ? LINUX_SYS_COPY_FILE_RANGE : LINUX_SYS_SENDFILE;
    struct task_transfer_state *state=task->transfer_io;
    int rc=0;
    if(state) {
        if(state->number==number && !__builtin_memcmp(state->args,args,sizeof(state->args))) {
#ifdef CONFIG_SWAP
            goto capture_offsets;
#else
            return 0;
#endif
        }
        task_transfer_cancel(task);
    }
    if(range && (uint32_t)args[5])return -EINVAL;
    int32_t input_fd=(int32_t)args[range ? 0 : 1],output_fd=(int32_t)args[range ? 2 : 0];
    struct task_file *input=task_file_for_io(task,input_fd),*output=task_file_for_io(task,output_fd);
    if(!input || !output || (input->flags&TASK_FILE_FLAG_PATH) || (output->flags&TASK_FILE_FLAG_PATH))return -EBADF;
    if(range && (input->node.type==RELIEFOS_FS_TYPE_DIR || output->node.type==RELIEFOS_FS_TYPE_DIR))return -EISDIR;
    if(!file_can_read(input) || !file_can_write(output))return -EBADF;
    if(input->node.type!=RELIEFOS_FS_TYPE_FILE || (input->node.flags&STORAGE_NODE_FLAG_PROC))return -EINVAL;
    if (!range && input->filp.f_op && !(input->filp.f_mode & FMODE_CAN_READ)) return -EINVAL;
    if(range && output->node.type!=RELIEFOS_FS_TYPE_FILE)return -EINVAL;
    if(!range && output->node.type!=RELIEFOS_FS_TYPE_FILE &&
       !(output->flags&(TASK_FILE_FLAG_PIPE|TASK_FILE_FLAG_SOCKET_UNIX|TASK_FILE_FLAG_SOCKET_INET)))return -EINVAL;
    if(output->flags&RELIEFOS_O_APPEND)return range ? -EBADF : -EINVAL;
    if(!vfs_path_node(&input->filp.f_path) ||
       (output->node.type==RELIEFOS_FS_TYPE_FILE && !vfs_path_node(&output->filp.f_path)))return -EBADF;
    if(range && !vfs_path_same_filesystem(&input->filp.f_path,&output->filp.f_path))return -EXDEV;
    state=kernel_malloc(sizeof(*state)+RELIEFOS_FS_IO_SLICE_BYTES);if(!state)return -ENOMEM;
    *state=(struct task_transfer_state){.range=range,.number=number,
        .input_user=args[range ? 1 : 2],.output_user=range ? args[3] : 0};
    __builtin_memcpy(state->args,args,sizeof(state->args));
    uint64_t count=args[range ? 4 : 3];state->count=count>0x7ffff000ULL ? 0x7ffff000ULL : count;
    task->transfer_io=state;
    state->input=task_file_get(input);
    if(state->input)state->output=task_file_get(output);
    rc=(!state->input || !state->output) ? -ENOMEM : 0;
    if(rc){task_transfer_cancel(task);return rc;}
#ifdef CONFIG_SWAP
capture_offsets:
    if(!(state->offsets_captured&1u)) {
        rc=transfer_offset(task,state->input_user,&state->input_position);
        if(!rc)state->offsets_captured|=1u;
    }
    if(!rc && !(state->offsets_captured&2u)) {
        rc=transfer_offset(task,state->output_user,&state->output_position);
        if(!rc)state->offsets_captured|=2u;
    }
    if(rc==KERNEL_SYSCALL_SWAP_CONTENDED)return rc;
#else
    rc=transfer_offset(task,state->input_user,&state->input_position);
    if(!rc)rc=transfer_offset(task,state->output_user,&state->output_position);
#endif
    if(rc)task_transfer_cancel(task);
    return rc;
}

/** @brief Reserve shared offsets together, then validate the actual source range.
 * @param task Execution-owned caller whose transfer state owns both OFDs.
 * @return Zero or negative busy/metadata/range errno. EAGAIN retains original
 * offsets and provider pins. No partial new reservation is acquired when the
 * peer OFD is owned by another task. Provider metadata I/O is synchronous.
 * Do not apply stored-file growth limits to generated control destinations.
 */
static int transfer_prepare(struct task_struct *task)
{
    struct task_transfer_state *state=task->transfer_io;
    if(state->prepared)return 0;
    if(!state->locked) {
        if((state->input->io_owner && state->input->io_owner!=task->pid) ||
           (state->output->io_owner && state->output->io_owner!=task->pid))return -EAGAIN;
        state->input->io_owner=state->output->io_owner=task->pid;state->locked=true;
        if(!state->input_user)state->input_position=state->input->filp.f_pos;
        if(!state->output_user)state->output_position=state->output->filp.f_pos;
    }
    if(state->input_position>INT64_MAX || state->output_position>INT64_MAX)return -EOVERFLOW;
    if(state->count>(uint64_t)INT64_MAX-state->input_position ||
       (state->output->node.type==RELIEFOS_FS_TYPE_FILE && state->count>(uint64_t)INT64_MAX-state->output_position))return -EOVERFLOW;
    struct kstat status;
    int rc=vfs_path_stat(&state->input->filp.f_path,&status);
    if(rc){state->waiting_io=rc==-EAGAIN && !fuse_daemon_replied_eagain(task);return rc;}
    state->waiting_io=false;
    if(status.size<0)return -EIO;
    uint64_t size=(uint64_t)status.size;
    if(state->input_position>=size)state->count=0;
    else if(state->count>size-state->input_position)state->count=size-state->input_position;
    if(state->range && state->count && vfs_path_same_inode(&state->input->filp.f_path,&state->output->filp.f_path) &&
       state->output_position<state->input_position+state->count &&
       state->input_position<state->output_position+state->count)return -EINVAL;
    if(state->output->node.type==RELIEFOS_FS_TYPE_FILE &&
       !(state->output->node.flags&(STORAGE_NODE_FLAG_PROC|STORAGE_NODE_FLAG_SYSFS|STORAGE_NODE_FLAG_CGROUP))) {
        rc=task_file_limit_write(task,state->output_position,&state->count,true);
        if(rc)return rc;
    }
    state->prepared=true;return 0;
}

/** @brief Publish accepted offsets without rereading mutable user inputs.
 * @param task Pinned destination task, whose MM may differ from active CR3.
 * @param state Borrowed transfer whose original offset snapshots remain live.
 * @return Zero or EFAULT if a destination is no longer writable. Execution
 * ownership is required; usercopy may fault without graph/module spinlocks.
 * This helper neither releases state nor acquires new filesystem references.
 */
static int transfer_publish_offsets(struct task_struct *task,struct task_transfer_state *state,
                                    bool prepare)
{
    const uint64_t pointers[]={state->input_user,state->output_user};
    const uint64_t positions[]={state->input_position,state->output_position};
    unsigned first=0;
#ifdef CONFIG_SWAP
    first=state->publish_index;
    if(prepare && !state->waiting_io)storage_release_task_io(task->pid);
#else
    (void)prepare;
#endif
    for(unsigned i=first;i<2;++i) {
        if(pointers[i]) {
#ifdef CONFIG_SWAP
            if(prepare) {
                int prep=swap_prepare_user_range(task,pointers[i],sizeof(int64_t),true);
                if(prep==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
                if(prep<0)return -EFAULT;
            }
#endif
            int64_t value=(int64_t)positions[i];
            if(user_copy_to_task(task,pointers[i],&value,sizeof(value))<0)return -EFAULT;
        }
#ifdef CONFIG_SWAP
        state->publish_index=(uint8_t)(i+1);
#endif
    }
    return 0;
}

#ifdef CONFIG_SWAP
/** @brief Prepare outstanding transfer offsets before dequeuing a caught signal.
 * @param task Live transfer owner at the outer execution writer.
 * @return Zero, SWAP_STORAGE_CONTENDED, or a terminal page error. A real
 * pending transfer is drained before release; no user alias survives a wait.
 * Permanent errors retain the ordinary interrupted-copy EFAULT behavior.
 */
int task_transfer_prepare_interrupt(struct task_struct *task)
{
    if(!task || !task->transfer_io || !task->transfer_io->total)return 0;
    struct task_transfer_state *state=task->transfer_io;
    if(state->waiting_io){storage_drain_task_io(task->pid);state->waiting_io=false;}
    storage_release_task_io(task->pid);
    const uint64_t pointers[]={state->input_user,state->output_user};
    for(unsigned i=state->publish_index;i<2;++i)if(pointers[i]) {
        int ret=swap_prepare_user_range(task,pointers[i],sizeof(int64_t),true);
        if(ret)return ret;
    }
    return 0;
}
#endif

/** @brief Keep accepted copy bytes visible to an interrupted syscall's caller.
 * @param task Current execution-owned task, nullable.
 * @return Accepted bytes, zero before any output, or EFAULT for an offset
 * output mapping removed during the wait. Drains before publication but leaves
 * original OFDs/state for common cleanup; no graph/module lock spans either.
 */
int64_t task_transfer_interrupt(struct task_struct *task)
{
    if(!task || !task->transfer_io)return 0;
    struct task_transfer_state *state=task->transfer_io;
    if(state->waiting_io){storage_drain_task_io(task->pid);state->waiting_io=false;}
    if(!state->total)return 0;
    transfer_notify(state);
    int rc=transfer_publish_offsets(task,state,false);return rc ? rc : (int64_t)state->total;
}

/** @brief Publish final offset outputs and release a completed copy exactly once.
 * @param task Current execution-owned task retaining its transfer state.
 * @return Completed bytes or negative errno; a pending sync retains state
 * for its flush only. An immediately committed proc diagnostic
 * has no deferred flush. User output addresses are revalidated before writing
 * and never reread for new input. Splice-family inode notifications are emitted
 * once before offset publication, including when that publication faults.
 * Final puts run without locks.
 */
static int64_t transfer_complete(struct task_struct *task)
{
    struct task_transfer_state *state=task->transfer_io;
    int64_t result=state->total ? (int64_t)state->total : state->error;
    transfer_notify(state);
    if(state->total && state->output && state->output->node.type==RELIEFOS_FS_TYPE_FILE && (state->output->flags&LINUX_O_DSYNC)
#ifdef CONFIG_SWAP
       && !state->sync_done
#endif
       ) {
        bool data_only=(state->output->flags&LINUX_O_SYNC)==LINUX_O_DSYNC;
#ifdef CONFIG_FUSE_FS
        task->fuse_daemon_eagain=false;
#endif
        int rc=state->output->provider_file ? vfs_file_sync(state->output->provider_file,data_only) :
            vfs_path_sync_after_write(&state->output->filp.f_path,data_only);
        if(rc==-EAGAIN && !fuse_daemon_replied_eagain(task)){state->waiting_io=true;return rc;}
        state->waiting_io=false;
        if(rc)result=rc;
#ifdef CONFIG_SWAP
        else state->sync_done=true;
#endif
    }
    if(result>=0){int rc=transfer_publish_offsets(task,state,true);
#ifdef CONFIG_SWAP
        if(rc==KERNEL_SYSCALL_SWAP_CONTENDED)return rc;
#endif
        if(rc)result=rc;}
    task_transfer_cancel(task);return result;
}

/** @brief Copy retained source bytes to the original output description.
 * @param state Owned transfer metadata with unread buffered bytes, required.
 * @param written Required output count, cleared before dispatch.
 * @return Zero or provider/stream errno, preserving short accepted progress
 * and the original destination's per-open write authority.
 * Callbacks run under execution ownership without graph/module locks; the
 * state owns provider code and stable kernel staging bytes through waits.
 */
static int transfer_output(struct task_transfer_state *state,uint32_t *written)
{
    struct task_file *output=state->output;
    const void *bytes=state->bytes+state->consumed;
    uint32_t count=state->buffered-state->consumed;*written=0;
    if(output->node.type==RELIEFOS_FS_TYPE_FILE)
        return output->provider_file ? vfs_file_write(output->provider_file,state->output_position,bytes,count,written) :
            vfs_path_write(&output->filp.f_path,state->output_position,bytes,count,written);
    int rc=output->flags&TASK_FILE_FLAG_PIPE ? kernel_write(&output->filp,bytes,count,NULL) :
        output->flags&TASK_FILE_FLAG_SOCKET_UNIX ? task_socket_write(output,bytes,count) :
        task_inet_write(output,bytes,count);
    if(rc<0)return rc;
    if((uint32_t)rc>count)return -EIO;
    *written=(uint32_t)rc;return 0;
}

/** @brief Drive a read/write phase pair without replaying already consumed data.
 * @param task Current execution-owned caller owning both descriptors.
 * @return Bytes, errno, or an internal EAGAIN/BLOCKED retry. Blocking waits
 * retain buffered data and offset snapshots even after partial output;
 * nonblocking stream or FUSE daemon EAGAIN returns accepted progress when nonzero.
 * Filesystem I/O is synchronous
 * for kernel-buffer safety; after a completed chunk, a 2ms fairness boundary
 * returns legal positive progress rather than imposing a fixed copy ceiling.
 */
static int64_t transfer_run(struct task_struct *task)
{
    struct task_transfer_state *state=task->transfer_io;
    storage_set_io_async_context(false);
    if(state->done)return transfer_complete(task);
    int rc=transfer_prepare(task);
    if(rc==-EAGAIN && !fuse_daemon_replied_eagain(task))return rc;
    if(rc){state->error=rc;state->done=true;return transfer_complete(task);}
    uint64_t started=time_work_counter_us();
    while(state->total<state->count) {
        if(!state->buffered) {
            uint64_t remaining=state->count-state->total;
            uint32_t length=remaining>RELIEFOS_FS_IO_SLICE_BYTES ? RELIEFOS_FS_IO_SLICE_BYTES : (uint32_t)remaining;
            uint32_t read=0;
            bool direct_ext = (state->input->flags & LINUX_O_DIRECT) &&
                state->input->node.flags == STORAGE_NODE_FLAG_EXT_FAMILY;
            struct storage_read_cursor *cursor = direct_ext ? NULL : &state->input->read_cursor;
            rc=state->input->provider_file ?
                vfs_file_read(state->input->provider_file,state->input_position,state->bytes,length,&read) :
                vfs_path_read_cursor(&state->input->filp.f_path,state->input_position,state->bytes,length,&read,cursor);
            if (rc == -EAGAIN && !read && !fuse_daemon_replied_eagain(task)) {
                state->waiting_io=true;
                return rc;
            }
            state->waiting_io=false;
            if (rc == -EAGAIN) storage_drain_task_io(task->pid);
            if (rc) state->error = rc;
            if(!read)break;
            state->buffered=read;state->consumed=0;
        }
        uint32_t written=0;
        rc=transfer_output(state,&written);
        if(written) {
            state->consumed+=written;state->total+=written;state->input_position+=written;
            if(!state->input_user)state->input->filp.f_pos=state->input_position;
            if(state->output->node.type==RELIEFOS_FS_TYPE_FILE) {
                state->output_position+=written;
                if(!state->output_user)state->output->filp.f_pos=state->output_position;
                state->output->node=*vfs_path_node(&state->output->filp.f_path);state->output->read_cursor.valid=0;
            }
        }
        if(rc==KERNEL_SYSCALL_BLOCKED)return rc;
        if(rc==-EAGAIN && !fuse_daemon_replied_eagain(task)) {
            state->waiting_io=state->output->node.type==RELIEFOS_FS_TYPE_FILE;
            bool nonblocking_stream=!state->waiting_io &&
                (state->output->flags&RELIEFOS_O_NONBLOCK);
            if(!nonblocking_stream || !state->total)return rc;
            break;
        }
        state->waiting_io=false;
        if(rc){state->error=rc;break;}
        if(!written)break;
        if(state->consumed<state->buffered)continue;
        state->buffered=state->consumed=0;
        if(state->error || time_work_counter_us()-started>=2000)break;
    }
    state->done=true;return transfer_complete(task);
}

/** @brief Transfer a regular input to a retained regular file or stream.
 * @param out_fd_arg Signed low-32-bit writable descriptor number.
 * @param in_fd_arg Signed low-32-bit readable regular descriptor number.
 * @param offset_arg Optional user signed-off_t input/output pointer.
 * @param count_arg Requested native byte count, capped to Linux MAX_RW_COUNT.
 * @return Bytes, negative errno or internal EAGAIN retry. Owns both canonical
 * OFDs and kernel bytes across waits; never resolves a diagnostic name. Caller
 * owns execution without graph/module locks. Identical OFDs are permitted.
 */
int64_t syscall_sendfile(uint64_t out_fd_arg,uint64_t in_fd_arg,uint64_t offset_arg,uint64_t count_arg)
{
    struct task_struct *task=sched_current_task();if(!task)return -EPERM;
    uint64_t args[]={out_fd_arg,in_fd_arg,offset_arg,count_arg,0,0};
    int rc=transfer_begin(task,false,args);return rc ? rc : transfer_run(task);
}

/** @brief Copy a nonoverlapping range inside one retained filesystem instance.
 * @param in_fd_arg Signed low-32-bit readable regular descriptor number.
 * @param off_in_arg Optional user signed-off_t source input/output pointer.
 * @param out_fd_arg Signed low-32-bit writable regular descriptor number.
 * @param off_out_arg Optional user signed-off_t destination input/output pointer.
 * @param len_arg Native requested bytes, capped to Linux MAX_RW_COUNT.
 * @param flags_arg Low-32-bit flags, currently zero; upper bits are ignored.
 * @return Bytes, negative errno or internal EAGAIN retry. Same inode with
 * nonoverlapping ranges is supported; append returns EBADF, directory EISDIR,
 * unsupported cross-filesystem copy EXDEV. Owns original OFDs/offset inputs
 * and staging bytes through retries; no names or graph/module locks across I/O.
 */
int64_t syscall_copy_file_range(uint64_t in_fd_arg,uint64_t off_in_arg,uint64_t out_fd_arg,
                                   uint64_t off_out_arg,uint64_t len_arg,uint64_t flags_arg)
{
    struct task_struct *task=sched_current_task();if(!task)return -EPERM;
    uint64_t args[]={in_fd_arg,off_in_arg,out_fd_arg,off_out_arg,len_arg,flags_arg};
    int rc=transfer_begin(task,true,args);return rc ? rc : transfer_run(task);
}

/** @brief Identify retained stream endpoints supported by splice.
 * @param file Pinned description. @return True for an Internet or UNIX socket.
 */
static bool splice_socket(const struct task_file *file)
{
    return file && (file->flags & (TASK_FILE_FLAG_SOCKET_UNIX | TASK_FILE_FLAG_SOCKET_INET));
}

/** @brief Identify sockets whose reads and writes preserve individual messages.
 * @param file Retained description under execution ownership.
 * @return True for a UNIX packet, UDP, raw/packet or netlink endpoint.
 */
static bool splice_packet(const struct task_file *file)
{
    if (file->flags & TASK_FILE_FLAG_SOCKET_UNIX) return !task_socket_is_stream(file);
    return file->kind == TASK_FILE_KIND_UDP || file->kind == TASK_FILE_KIND_PACKET ||
           file->kind == TASK_FILE_KIND_NETLINK;
}

/** @brief Capture a splice offset without requiring its eventual output to be writable yet.
 * @param task Calling task. @param address Optional user signed offset pointer.
 * @param position Required snapshot output. @return Zero, EFAULT or prerequisite contention.
 * Linux permits readable offset inputs to fail publication after the transfer.
 */
static int splice_offset(struct task_struct *task, uint64_t address, uint64_t *position)
{
    if (!address) return 0;
    int rc = swap_prepare_user_range(task, address, sizeof(int64_t), false);
    if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    if (rc < 0 || user_copy_from_task(task, position, address, sizeof(*position)) < 0) return -EFAULT;
    return 0;
}

/** @brief Import immutable vmsplice vector metadata once, before transferring pages.
 * @param task Execution-owned transfer owner. @return Zero, errno or prerequisite contention.
 * Bounds-checks every original vector before applying MAX_RW_COUNT, without prefaulting data.
 */
static int splice_vectors(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    if (state->vectors_captured) return 0;
    uint64_t count = state->args[2];
    if (count > UIO_MAXIOV) return -EINVAL;
    if (count) {
        int rc = swap_prepare_user_range(task, state->args[1], count * sizeof(struct iovec), false);
        if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
        if (rc < 0) return -EFAULT;
        state->vectors = kernel_malloc(count * sizeof(*state->vectors));
        if (!state->vectors) return -ENOMEM;
        if (user_copy_from_task(task, state->vectors, state->args[1], count * sizeof(*state->vectors)) < 0) return -EFAULT;
    }
    state->vector_count = (uint32_t)count;
    for (uint32_t i = 0; i < count; ++i) {
        struct iovec *vector = &state->vectors[i];
        uint64_t address = (uintptr_t)vector->iov_base, length = vector->iov_len;
        if (length > INT64_MAX) return -EINVAL;
        if (address >= RELIEFNT_USER_TOP || length > RELIEFNT_USER_TOP - address) return -EFAULT;
        if (length > 0x7ffff000ULL - state->count) vector->iov_len = 0x7ffff000ULL - state->count;
        state->count += vector->iov_len;
    }
    state->vectors_captured = true;
    return 0;
}

/** @brief Retain the original descriptors and initialize one splice-family invocation.
 * @param task Current task. @param number Native syscall number.
 * @param args Meaningful register arguments, with unused registers zeroed.
 * @return Zero, errno or prerequisite contention. Retried calls reuse OFDs and imported metadata.
 */
static int splice_begin(struct task_struct *task, uint64_t number, const uint64_t args[6])
{
    struct task_transfer_state *state = task->transfer_io;
    if (!state) {
        struct task_file *input = task_file_for_io(task, (int32_t)args[0]);
        struct task_file *output = number == LINUX_SYS_VMSPLICE ? NULL :
            task_file_for_io(task, (int32_t)args[number == LINUX_SYS_SPLICE ? 2 : 1]);
        if (!input || (input->flags & TASK_FILE_FLAG_PATH) ||
            (number != LINUX_SYS_VMSPLICE && (!output || (output->flags & TASK_FILE_FLAG_PATH)))) return -EBADF;
        if (number == LINUX_SYS_VMSPLICE && file_can_write(input)) { output = input; input = NULL; }
        state = kernel_malloc(sizeof(*state));
        if (!state) return -ENOMEM;
        *state = (struct task_transfer_state){.number = number, .pipe_call = true,
            .flags = (uint32_t)args[number == LINUX_SYS_SPLICE ? 5 : 3]};
        __builtin_memcpy(state->args, args, sizeof(state->args));
        task->transfer_io = state;
        state->input = input ? task_file_get(input) : NULL;
        state->output = output ? task_file_get(output) : NULL;
        if ((input && !state->input) || (output && !state->output)) return -ENOMEM;
        if (number != LINUX_SYS_VMSPLICE) {
            uint64_t count = args[number == LINUX_SYS_SPLICE ? 4 : 2];
            state->count = count > 0x7ffff000ULL ? 0x7ffff000ULL : count;
        }
        if (number == LINUX_SYS_SPLICE) {
            state->input_user = args[1]; state->output_user = args[3];
            if (((input->flags & TASK_FILE_FLAG_PIPE) && args[1]) ||
                ((output->flags & TASK_FILE_FLAG_PIPE) && args[3])) return -ESPIPE;
        }
    }
    if (number == LINUX_SYS_VMSPLICE) return splice_vectors(task);
    if (!(state->pipe_offsets & 1u)) {
        int rc = splice_offset(task, state->output_user, &state->output_position);
        if (rc) return rc;
        state->pipe_offsets |= 1u;
    }
    if (!(state->pipe_offsets & 2u)) {
        int rc = splice_offset(task, state->input_user, &state->input_position);
        if (rc) return rc;
        state->pipe_offsets |= 2u;
    }
    return 0;
}

/** @brief Validate splice endpoint support and reserve nonpipe shared offsets together.
 * @param task Execution-owned transfer owner. @return Zero or negative errno/retry.
 * Pipe offsets and descriptor rights precede type checks. No pipe reservation is held on offset waits.
 */
static int splice_prepare(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    if (state->prepared) return 0;
    struct task_file *input = state->input, *output = state->output;
    if ((input && !file_can_read(input)) || (output && !file_can_write(output))) return -EBADF;
    bool in_pipe = input && (input->flags & TASK_FILE_FLAG_PIPE);
    bool out_pipe = output && (output->flags & TASK_FILE_FLAG_PIPE);
    if (state->number == LINUX_SYS_VMSPLICE) {
        if (state->count && !in_pipe && !out_pipe) return -EBADF;
        state->prepared = true; return 0;
    }
    if ((!in_pipe && !out_pipe) || (state->number == LINUX_SYS_TEE && !(in_pipe && out_pipe))) return -EINVAL;
    if (in_pipe && out_pipe && input->aux == output->aux) return -EINVAL;
    if (in_pipe && out_pipe) { state->prepared = true; return 0; }
    struct task_file *file = in_pipe ? output : input;
    uint64_t pointer = in_pipe ? state->output_user : state->input_user;
    if (splice_socket(file)) {
        if (pointer) return -EINVAL;
    } else if (file->node.type != RELIEFOS_FS_TYPE_FILE &&
               !(file->flags & TASK_FILE_FLAG_DEV_BLOCK) &&
               (!file->filp.f_op || (in_pipe ? !file->filp.f_op->splice_write :
                                                !file->filp.f_op->splice_read))) return -EINVAL;
    if (in_pipe && (output->flags & RELIEFOS_O_APPEND)) return -EINVAL;
    if (!splice_socket(file)) {
        if (!state->locked) {
            if (file->io_owner && file->io_owner != task->pid) return -EAGAIN;
            file->io_owner = task->pid; state->locked = true;
            if (!pointer) {
                if (in_pipe) state->output_position = file->filp.f_pos;
                else state->input_position = file->filp.f_pos;
            }
        }
        uint64_t position = in_pipe ? state->output_position : state->input_position;
        if (position > INT64_MAX || state->args[4] > INT64_MAX - position) return -EINVAL;
        if (in_pipe && !file->character_file) {
            int rc = task_file_limit_write(task, position, &state->count, true);
            if (rc) return rc;
        }
    }
    state->prepared = true;
    return 0;
}

/** @brief Advance an imported vector cursor after committed progress.
 * @param state Owned transfer. @param count Accepted bytes bounded by the imported total.
 */
static void splice_advance_vectors(struct task_transfer_state *state, uint32_t count)
{
    while (state->vector_index < state->vector_count) {
        uint64_t remaining = state->vectors[state->vector_index].iov_len - state->vector_offset;
        if (count < remaining) { state->vector_offset += count; return; }
        count -= (uint32_t)remaining;
        state->vector_offset = 0;
        ++state->vector_index;
        if (!count && state->vector_index < state->vector_count &&
            state->vectors[state->vector_index].iov_len) return;
    }
}

/** @brief Map user frames into free pipe slots with stable shared reference owners.
 * @param task Execution-owned vmsplice source. @return Progress, errno or an internal wait.
 * Page preparation precedes pinning. Published frames survive task exit, unmap, fork and tee.
 */
static int64_t splice_user_to_pipe(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    splice_advance_vectors(state, 0);
    while (state->total < state->count) {
        int rc = task_pipe_reserve(state->output, true,
            state->total || (state->flags & SPLICE_F_NONBLOCK));
        if (rc < 0) return rc;
        struct iovec *vector = &state->vectors[state->vector_index];
        uint64_t address = (uintptr_t)vector->iov_base + state->vector_offset;
        uint32_t offset = address & 4095u, length = 4096u - offset;
        if (length > vector->iov_len - state->vector_offset) length = (uint32_t)(vector->iov_len - state->vector_offset);
        rc = swap_prepare_user_range(task, address, length, false);
        if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
        if (rc < 0) return -EFAULT;
        struct page *page = task_pipe_page_pin(task, address & ~4095ULL, &rc);
        if (!page) return rc;
        rc = task_pipe_append(state->output, page, offset, length);
        if (rc < 0) { put_page(page); return rc; }
        state->total += length;
        splice_advance_vectors(state, length);
    }
    return 0;
}

/** @brief Copy one reserved pipe slice through immutable destination vectors.
 * @param task Execution-owned caller. @param bytes Borrowed reserved pipe data.
 * @param length Slice length bounded by remaining vector capacity.
 * @return Zero, EFAULT or prerequisite contention. Consume the slice only after full success.
 */
static int splice_copy_to_vectors(struct task_struct *task, const void *bytes, uint32_t length)
{
    struct task_transfer_state *state = task->transfer_io;
    uint32_t index = state->vector_index, copied = 0;
    uint64_t offset = state->vector_offset;
    while (copied < length) {
        const struct iovec *vector = &state->vectors[index];
        uint64_t remaining = vector->iov_len - offset;
        if (!remaining) { ++index; offset = 0; continue; }
        uint32_t take = remaining < length - copied ? (uint32_t)remaining : length - copied;
        uint64_t address = (uintptr_t)vector->iov_base + offset;
        int rc = swap_prepare_user_range(task, address, take, true);
        if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
        if (rc < 0 || user_copy_to_task(task, address, (const uint8_t *)bytes + copied, take) < 0) return -EFAULT;
        copied += take; offset += take;
    }
    return 0;
}

/** @brief Consume pipe slices only after successful vmsplice destination copies.
 * @param task Execution-owned caller. @return Zero, errno or an internal wait.
 * Reads return available progress without waiting for additional pipe writers.
 */
static int64_t splice_pipe_to_user(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    while (state->total < state->count) {
        int rc = task_pipe_reserve(state->input, false,
            state->total || (state->flags & SPLICE_F_NONBLOCK));
        if (rc <= 0) return rc;
        const void *bytes = NULL;
        uint32_t length = task_pipe_peek(state->input, &bytes);
        if (length > state->count - state->total) length = (uint32_t)(state->count - state->total);
        rc = splice_copy_to_vectors(task, bytes, length);
        if (rc) return rc;
        task_pipe_consume(state->input, length);
        state->total += length;
        splice_advance_vectors(state, length);
    }
    return 0;
}

/** @brief Read a nonpipe source into an owned unpublished pipe page or packet buffer.
 * @param state Owned transfer. @param bytes Writable stable kernel destination.
 * @param length Destination capacity, spanning the full packet receive extent.
 * @param read Required accepted count output. @return Zero, errno or a stream wait.
 */
static int splice_read_bytes(struct task_transfer_state *state, void *bytes, uint32_t length, uint32_t *read)
{
    struct task_file *input = state->input;
    *read = 0;
    if (splice_socket(input)) {
        int rc = input->flags & TASK_FILE_FLAG_SOCKET_UNIX ?
            task_socket_splice_read(input, bytes, length, state->flags & SPLICE_F_NONBLOCK) :
            task_inet_read(input, bytes, length);
        if (rc < 0) return rc;
        *read = (uint32_t)rc; return 0;
    }
    bool direct_ext = (input->flags & LINUX_O_DIRECT) && input->node.flags == STORAGE_NODE_FLAG_EXT_FAMILY;
    struct storage_read_cursor *cursor = direct_ext ? NULL : &input->read_cursor;
    return input->provider_file ? vfs_file_read(input->provider_file, state->input_position, bytes, length, read) :
        vfs_path_read_cursor(&input->filp.f_path, state->input_position, bytes, length, read, cursor);
}

/** @brief Receive one socket message into all admitted destination pipe slots.
 * @param task Execution-owned transfer owner.
 * @return Zero, socket errno or BLOCKED. All page allocation precedes consumption
 * of the message. Linux packet truncation uses the requested extent and available
 * slots together. Temporary pages and the receive buffer retire before a wait.
 */
static int splice_packet_to_pipe(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    bool nonblocking = (state->flags & SPLICE_F_NONBLOCK) || (state->output->flags & RELIEFOS_O_NONBLOCK);
    int available = task_pipe_reserve(state->output, true, nonblocking);
    if (available < 0) return available;
    uint32_t length = state->count < (uint64_t)available ? (uint32_t)state->count : (uint32_t)available;
    uint32_t slots = (length + 4095u) / 4096u;
    struct page **pages = kernel_malloc(slots * sizeof(*pages) + length);
    if (!pages) return -ENOMEM;
    void *bytes = pages + slots;
    uint32_t allocated = 0, read = 0;
    int rc = -ENOMEM;
    for (; allocated < slots; ++allocated) {
        pages[allocated] = alloc_page(GFP_KERNEL_ACCOUNT);
        if (!pages[allocated]) goto release;
    }
    rc = splice_read_bytes(state, bytes, length, &read);
    if (read > length) { rc = -EIO; goto release; }
    for (uint32_t i = 0, copied = 0; copied < read; ++i) {
        uint32_t take = read - copied < 4096u ? read - copied : 4096u;
        __builtin_memcpy(page_address(pages[i]), (uint8_t *)bytes + copied, take);
        int accepted = task_pipe_append(state->output, pages[i], 0, take);
        if (accepted < 0) { rc = accepted; break; }
        pages[i] = NULL;
        state->total += take;
        copied += take;
    }
release:
    for (uint32_t i = 0; i < allocated; ++i) if (pages[i]) put_page(pages[i]);
    kernel_free(pages);
    return rc;
}

/** @brief Fill reserved pipe slots directly from a file or stream.
 * @param task Execution-owned caller. @return Zero, errno or a retained provider/pipe wait.
 * A write reservation protects the free slot while a source callback is suspended.
 */
static int64_t splice_file_to_pipe(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    if (splice_packet(state->input)) return splice_packet_to_pipe(task);
    bool nonblocking = (state->flags & SPLICE_F_NONBLOCK) || (state->output->flags & RELIEFOS_O_NONBLOCK);
    uint64_t started = time_work_counter_us();
    while (state->total < state->count) {
        int rc = task_pipe_reserve(state->output, true, nonblocking || state->total);
        if (rc < 0) return rc;
        if (state->input->filp.f_op && state->input->filp.f_op->splice_read) {
            struct pipe_inode_info *pipe = get_pipe_info(&state->output->filp, true);
            if (!pipe) return -EINVAL;
            loff_t pos = state->input_position;
            pipe_lock(pipe);
            ssize_t n = vfs_splice_read(&state->input->filp, &pos, pipe,
                                        state->count - state->total, state->flags);
            pipe_unlock(pipe);
            if (n > 0) {
                state->total += n;
                state->input_position = pos;
                if (!state->input_user) state->input->filp.f_pos = pos;
            }
            return n < 0 ? n : 0;
        }
        if (!state->page) state->page = alloc_page(GFP_KERNEL_ACCOUNT);
        if (!state->page) return -ENOMEM;
        uint32_t length = state->count - state->total < 4096 ? (uint32_t)(state->count - state->total) : 4096u;
        uint32_t read = 0;
        rc = splice_read_bytes(state, page_address(state->page), length, &read);
        if (read > length) return -EIO;
        if (rc == -EAGAIN && read) storage_drain_task_io(task->pid);
        state->waiting_io = rc == -EAGAIN && !read &&
            !splice_socket(state->input) && !fuse_daemon_replied_eagain(task);
        if (read) {
            int accepted = task_pipe_append(state->output, state->page, 0, read);
            if (accepted < 0) return accepted;
            state->page = NULL; state->total += read;
            if (!splice_socket(state->input)) {
                state->input_position += read;
                if (!state->input_user) state->input->filp.f_pos = state->input_position;
            }
        }
        if (rc || !read || read < length || splice_socket(state->input) || time_work_counter_us() - started >= 2000) return rc;
    }
    return 0;
}

/** @brief Send one pipe slice without consuming unaccepted source bytes.
 * @param state Owned transfer. @param bytes Reserved mapping. @param length Slice count.
 * @param written Required accepted count output. @return Zero, errno or a stream wait.
 */
static int splice_write_page(struct task_transfer_state *state, const void *bytes, uint32_t length, uint32_t *written)
{
    struct task_file *output = state->output;
    *written = 0;
    if (splice_socket(output)) {
        int rc = output->flags & TASK_FILE_FLAG_SOCKET_UNIX ?
            task_socket_write(output, bytes, length) : task_inet_write(output, bytes, length);
        if (rc == -EPIPE) (void)sched_signal_user_task(sched_current_pid(), 13);
        if (rc < 0) return rc;
        *written = (uint32_t)rc; return 0;
    }
    return output->provider_file ? vfs_file_write(output->provider_file, state->output_position, bytes, length, written) :
        vfs_path_write(&output->filp.f_path, state->output_position, bytes, length, written);
}

/** @brief Send up to sixteen pipe slices as one packet-preserving socket message.
 * @param state Retained transfer whose input head is reserved.
 * @param length In/out requested and gathered byte count.
 * @param written Required accepted byte output, cleared even on allocation failure.
 * @return Zero, socket errno or BLOCKED. The protocol copies accepted bytes before
 * return. Unaccepted bytes remain in the pipe, with no temporary buffer across waits.
 */
static int splice_write_packet(struct task_transfer_state *state, uint32_t *length, uint32_t *written)
{
    struct iovec vectors[16];
    *written = 0;
    *length = task_pipe_peek_vectors(state->input, vectors, 16, *length);
    if (!*length) return -EIO;
    uint8_t *bytes = kernel_malloc(*length);
    if (!bytes) return -ENOMEM;
    uint32_t copied = 0;
    for (uint32_t i = 0; copied < *length; ++i) {
        __builtin_memcpy(bytes + copied, vectors[i].iov_base, vectors[i].iov_len);
        copied += (uint32_t)vectors[i].iov_len;
    }
    int rc = splice_write_page(state, bytes, *length, written);
    kernel_free(bytes);
    return rc;
}

/** @brief Drain pipe slices while retaining the original pipe head across waits.
 * @param task Execution-owned caller. @return Zero, errno or a retained provider/stream wait.
 * Source bytes and page owners retire only after accepted output, including short writes.
 */
static int64_t splice_pipe_to_file(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    bool nonblocking = (state->flags & SPLICE_F_NONBLOCK) || (state->input->flags & RELIEFOS_O_NONBLOCK);
    bool packet = splice_packet(state->output);
    uint64_t started = time_work_counter_us();
    while (state->total < state->count) {
        int rc = task_pipe_reserve(state->input, false, nonblocking || state->total);
        if (rc <= 0) return rc;
        if (state->output->filp.f_op && state->output->filp.f_op->splice_write) {
            struct pipe_inode_info *pipe = get_pipe_info(&state->input->filp, true);
            if (!pipe) return -EINVAL;
            loff_t pos = state->output_position;
            ssize_t n = state->output->filp.f_op->splice_write(pipe, &state->output->filp,
                                        &pos, state->count - state->total, state->flags);
            if (n > 0) {
                state->total += n;
                state->output_position = pos;
                if (!state->output_user) state->output->filp.f_pos = pos;
            }
            return n < 0 ? n : 0;
        }
        const void *bytes = NULL;
        uint32_t length = task_pipe_peek(state->input, &bytes);
        if (length > state->count - state->total) length = (uint32_t)(state->count - state->total);
        uint32_t written = 0;
        if (packet) {
            length = (uint32_t)(state->count - state->total);
            rc = splice_write_packet(state, &length, &written);
        } else rc = splice_write_page(state, bytes, length, &written);
        if (written > length) return -EIO;
        if (rc == -EAGAIN && written) storage_drain_task_io(task->pid);
        state->waiting_io = rc == -EAGAIN && !written &&
            !splice_socket(state->output) && !fuse_daemon_replied_eagain(task);
        if (written) {
            task_pipe_consume(state->input, written);
            state->total += written;
            if (!splice_socket(state->output)) {
                state->output_position += written;
                if (!state->output_user) state->output->filp.f_pos = state->output_position;
                if (vfs_path_node(&state->output->filp.f_path)) state->output->node = *vfs_path_node(&state->output->filp.f_path);
                state->output->read_cursor.valid = 0;
            }
        }
        if (rc || written < length || time_work_counter_us() - started >= 2000) return rc;
    }
    return 0;
}

/** @brief Run a retained splice-family invocation through its page path.
 * @param task Execution-owned caller. @return Linux result, errno or retained kernel wait.
 * Final EAGAIN retires state. Storage waits retain state for entry classification.
 */
static int64_t splice_run(struct task_struct *task)
{
    struct task_transfer_state *state = task->transfer_io;
    storage_set_io_async_context(false);
    if (state->done) return transfer_complete(task);
    int64_t rc = splice_prepare(task);
    if (rc == -EAGAIN) return rc;
    if (!rc && state->count) {
        if (state->number == LINUX_SYS_VMSPLICE)
            rc = state->output ? splice_user_to_pipe(task) : splice_pipe_to_user(task);
        else if ((state->input->flags & TASK_FILE_FLAG_PIPE) && (state->output->flags & TASK_FILE_FLAG_PIPE)) {
            bool nonblocking = (state->flags & SPLICE_F_NONBLOCK) ||
                ((state->input->flags | state->output->flags) & RELIEFOS_O_NONBLOCK);
            rc = task_pipe_link(state->input, state->output, (uint32_t)state->count, nonblocking, state->number == LINUX_SYS_TEE);
            if (rc > 0) { state->total = (uint64_t)rc; rc = 0; }
        } else rc = state->input->flags & TASK_FILE_FLAG_PIPE ? splice_pipe_to_file(task) : splice_file_to_pipe(task);
    }
    if (rc == KERNEL_SYSCALL_SWAP_CONTENDED || (rc == -EAGAIN && state->waiting_io)) return rc;
    if (rc == KERNEL_SYSCALL_BLOCKED && !state->total) return rc;
    state->error = rc < 0 && rc != KERNEL_SYSCALL_BLOCKED ? (int)rc : 0;
    state->done = true;
    return transfer_complete(task);
}

/** @brief Enter splice, tee or vmsplice with Linux flag and zero-count precedence.
 * @param number One splice-family syscall number. @param a0 First register argument.
 * @param a1 Second register argument. @param a2 Third register argument.
 * @param a3 Fourth register argument. @param a4 Fifth register argument.
 * @param a5 Sixth register argument.
 * @return Accepted bytes, Linux errno or an internal continuation status.
 * Pins original OFDs, offset inputs, imported vectors and pages through waits.
 */
int64_t syscall_splice(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5)
{
    if (number == LINUX_SYS_SPLICE && !a4) return 0;
    uint32_t flags = (uint32_t)(number == LINUX_SYS_SPLICE ? a5 : a3);
    if (flags & ~SPLICE_F_ALL) return -EINVAL;
    if (number == LINUX_SYS_TEE && !a2) return 0;
    struct task_struct *task = sched_current_task();
    if (!task) return -EPERM;
    uint64_t args[] = {a0, a1, a2, a3, number == LINUX_SYS_SPLICE ? a4 : 0, number == LINUX_SYS_SPLICE ? a5 : 0};
    if (task->transfer_io && (task->transfer_io->number != number ||
        __builtin_memcmp(task->transfer_io->args, args, sizeof(args)))) task_transfer_cancel(task);
    int rc = splice_begin(task, number, args);
    if (rc == KERNEL_SYSCALL_SWAP_CONTENDED) return rc;
    if (rc) { task_transfer_cancel(task); return rc; }
    return splice_run(task);
}
