#include <reliefnt/graphics_service.h>
#include <reliefnt/lock_profile.h>
#include "internal.h"
#include <reliefnt/proc_stats.h>
#include <reliefnt/module.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/usb.h>
#include <reliefnt/fsnotify.h>
#include <reliefnt/fsnotify_vfs.h>
#include <reliefnt/seccomp.h>
#include <reliefnt/storage_wait.h>
#include <reliefnt/fuse.h>
#include <linux/inotify.h>
#include <linux/wait.h>

/** @brief Distinguish a nonblocking stream result from an internal I/O wait.
 * @param task Current task under execution ownership, nullable.
 * @param number Native Linux syscall number.
 * @param fd First argument interpreted as the admitted original descriptor.
 * @return One for userspace-visible EAGAIN, zero for a retryable storage wait.
 * Regular files ignore O_NONBLOCK; sendfile tests its output stream and
 * copy_file_range never turns disk waits into nonblocking errors. No callback,
 * allocation, reference transfer or graph/module lock occurs.
 */
static int syscall_eagain_is_nonblocking_device(struct task *task,
                                                uint64_t number, uint64_t fd);

/** @brief Match only explicitly selected executable paths; tracing is disabled by default. */
static bool syscall_trace_task(const struct task *task);

/** @brief Pin a retryable file operation's description across waits and signals.
 * @param task Calling task under execution ownership, or NULL.
 * @param number Linux syscall number.
 * @param fd Descriptor argument as signed low-32 bits; mmap uses argument five.
 * Numeric waitid selectors pass -1 and do not acquire a file description.
 * @param arg2 Third syscall argument for finit_module flag preflight, or mmap
 * fourth-argument flags so anonymous mappings ignore their numeric descriptor;
 * fcntl uses its unsigned command to admit only byte-range lock operations.
 * @return Zero or negative authorization/validation/allocation errno. A matching
 * retry keeps the same object even if another thread closes/reuses fd; task_release_syscall_file ends ownership.
 */
static int task_begin_syscall_io(struct task *task, uint64_t number, int32_t fd,
                                  uint64_t arg2);

static char syscall_trace_prefix[128];
/** @brief Distinguish a nonblocking stream result from an internal I/O wait.
 * @param task Current task under execution ownership, nullable.
 * @param number Native Linux syscall number.
 * @param fd First argument interpreted as the admitted original descriptor.
 * @return One for userspace-visible EAGAIN, zero for a retryable storage wait.
 * Regular files ignore O_NONBLOCK; sendfile tests its output stream and
 * copy_file_range never turns disk waits into nonblocking errors. No callback,
 * allocation, reference transfer or graph/module lock occurs.
 */
static int syscall_eagain_is_nonblocking_device(struct task *task,
                                                uint64_t number, uint64_t fd)
{
    struct task_pty_fd *endpoint;
    struct task_file *file;
    /* Splice-family handlers retain state for internal storage waits and
     * retire it before returning a userspace-visible nonblocking result. */
    if (number == LINUX_SYS_SPLICE || number == LINUX_SYS_TEE || number == LINUX_SYS_VMSPLICE)
        return !task || !task->transfer_io;
    if(number==LINUX_SYS_COPY_FILE_RANGE)return 0;
    if(number==LINUX_SYS_SENDFILE) {
        file=task_file_for_io(task,(int)fd);
        return file && (file->flags&RELIEFOS_O_NONBLOCK) &&
            (file->flags&(TASK_FILE_FLAG_PIPE|TASK_FILE_FLAG_SOCKET_UNIX|TASK_FILE_FLAG_SOCKET_INET));
    }
    if (number == LINUX_SYS_RECV || number == LINUX_SYS_RECVFROM ||
        number == LINUX_SYS_RECVMSG || number == LINUX_SYS_SEND ||
        number == LINUX_SYS_SENDTO || number == LINUX_SYS_SENDMSG ||
        number == LINUX_SYS_ACCEPT || number == LINUX_SYS_ACCEPT4 ||
        number == LINUX_SYS_CONNECT) {
        /* The dedicated socket calls report EAGAIN for genuinely nonblocking
         * descriptors; the rewind path below would otherwise park the caller
         * inside the kernel until data or space appears, silently disabling
         * every user-space poll/deadline loop built on these calls. */
        file = task_file_for_io(task, (int)fd);
        return file && (file->flags & RELIEFOS_O_NONBLOCK) ? 1 : 0;
    }
    if (number != LINUX_SYS_READ && number != LINUX_SYS_WRITE &&
        number != LINUX_SYS_PREAD64 &&
        number != LINUX_SYS_READV && number != LINUX_SYS_WRITEV &&
        number != LINUX_SYS_PREADV && number != LINUX_SYS_PWRITEV &&
        number != LINUX_SYS_PREADV2 && number != LINUX_SYS_PWRITEV2) {
        return 0;
    }
    endpoint = task_pty_for_io(task, (int)fd);
    if (endpoint) {
        return (task_pty_status(endpoint) & RELIEFOS_O_NONBLOCK) != 0;
    }
    file = task_file_for_io(task, (int)fd);
    /* DRM event reads use EAGAIN as the userspace-visible empty-queue result
     * for O_NONBLOCK. Positional scalar/vector reads enter the same read
     * operation, so they must escape the storage retry loop as well. Keep
     * this scoped to reads; DRM ioctl EAGAIN may have other meanings. */
    if (file && (number == LINUX_SYS_READ || number == LINUX_SYS_READV ||
                 number == LINUX_SYS_PREAD64 || number == LINUX_SYS_PREADV ||
                 number == LINUX_SYS_PREADV2) &&
        file->drm_file &&
        (file->flags & RELIEFOS_O_NONBLOCK)) {
        return 1;
    }
    if (file && (file->flags & RELIEFOS_O_NONBLOCK)) {
#ifdef CONFIG_FUSE_FS
        if (file->fuse_connection) return 1;
#endif
        if (file->flags & (TASK_FILE_FLAG_PIPE |
                           TASK_FILE_FLAG_SOCKET_UNIX |
                           TASK_FILE_FLAG_SOCKET_INET |
                           TASK_FILE_FLAG_EVENTFD |
                           TASK_FILE_FLAG_TIMERFD)) {
            return 1;
        }
        if (file->kind == TASK_FILE_KIND_SIGNALFD || file->kind == TASK_FILE_KIND_INOTIFY) return 1;
        if ((file->flags & TASK_FILE_FLAG_DEV_NODE) &&
            (task_device_is_evdev(file) ||
             task_device_is(file, STORAGE_DEV_KIND_CONSOLE) ||
             task_device_is(file, STORAGE_DEV_KIND_KMSG) ||
             task_device_is(file, STORAGE_DEV_KIND_RANDOM) ||
             task_device_is(file, STORAGE_DEV_KIND_SERIAL) ||
             task_device_is(file, STORAGE_DEV_KIND_AUDIO) ||
             (file->node.flags & (STORAGE_NODE_FLAG_AUDIO_CONTROL |
                                  STORAGE_NODE_FLAG_AUDIO_TIMER)))) {
            return 1;
        }
    }
    return 0;
}

/** @brief Parse the optional boot syscall-trace=/path/prefix diagnostic filter. */
void syscall_trace_configure(const char *cmdline)
{
    static const char option[] = "syscall-trace=";
    syscall_trace_prefix[0] = 0;
    for (const char *p = cmdline; p && *p; ++p) {
        if (p != cmdline && p[-1] != ' ') continue;
        unsigned i = 0;
        while (option[i] && p[i] == option[i]) ++i;
        if (option[i]) continue;
        p += i;
        for (i = 0; p[i] && p[i] != ' ' && i + 1 < sizeof(syscall_trace_prefix); ++i)
            syscall_trace_prefix[i] = p[i];
        syscall_trace_prefix[i] = 0;
        return;
    }
}

/** @brief Match only explicitly selected executable paths; tracing is disabled by default. */
static bool syscall_trace_task(const struct task *task)
{
    if (!task || !syscall_trace_prefix[0]) return false;
    for (unsigned i = 0; syscall_trace_prefix[i]; ++i)
        if (task->path[i] != syscall_trace_prefix[i]) return false;
    return true;
}

/** @brief Pin a retryable file operation's description across waits and signals.
 * @param task Calling task under execution ownership, or NULL.
 * @param number Linux syscall number.
 * @param fd Descriptor argument as signed low-32 bits; mmap uses argument five.
 * @param arg2 Third syscall argument for finit_module flag preflight, or mmap
 * fourth-argument flags so anonymous mappings ignore their numeric descriptor;
 * fcntl uses its unsigned command to admit only byte-range lock operations.
 * @return Zero or negative authorization/validation/allocation errno. A matching
 * retry keeps the same object even if another thread closes/reuses fd; task_release_syscall_file ends ownership.
 */
static int task_begin_syscall_io(struct task *task, uint64_t number, int32_t fd,
                                  uint64_t arg2)
{
    uint32_t command = (uint32_t)arg2;
    bool file_io = (number==LINUX_SYS_MMAP && !((uint32_t)arg2&LINUX_MAP_ANONYMOUS)) ||
        (number == LINUX_SYS_FCNTL &&
         ((command >= LINUX_F_GETLK && command <= LINUX_F_SETLKW) ||
          (command >= LINUX_F_OFD_GETLK && command <= LINUX_F_OFD_SETLKW))) ||
        number == __NR_fsconfig || number == __NR_fsmount || number == __NR_move_mount ||
        number == __NR_pidfd_send_signal || (number == LINUX_SYS_WAITID && fd >= 0) ||
        number == LINUX_SYS_READ || number == LINUX_SYS_WRITE ||
        number == LINUX_SYS_EPOLL_WAIT || number == LINUX_SYS_EPOLL_PWAIT ||
        number == LINUX_SYS_EPOLL_PWAIT2 ||
        number == LINUX_SYS_FINIT_MODULE ||
        number == LINUX_SYS_FSTAT || number == LINUX_SYS_FSTATFS ||
        number == LINUX_SYS_FCHMOD || number == LINUX_SYS_FCHOWN || number == LINUX_SYS_FCHDIR ||
        number == LINUX_SYS_FTRUNCATE || number == LINUX_SYS_FALLOCATE ||
        number == LINUX_SYS_GETDENTS || number == LINUX_SYS_GETDENTS64 ||
        number == LINUX_SYS_FSYNC || number == LINUX_SYS_FDATASYNC ||
        number == LINUX_SYS_SYNCFS || number == LINUX_SYS_LSEEK ||
        number == LINUX_SYS_TIMERFD_SETTIME || number == LINUX_SYS_TIMERFD_GETTIME ||
        number == LINUX_SYS_INOTIFY_ADD_WATCH || number == LINUX_SYS_INOTIFY_RM_WATCH ||
        number == LINUX_SYS_UTIMENSAT || number == LINUX_SYS_FUTIMESAT ||
        number == LINUX_SYS_IOCTL ||
        number == LINUX_SYS_PREAD64 || number == LINUX_SYS_PWRITE64 ||
        number == LINUX_SYS_READV || number == LINUX_SYS_WRITEV ||
        number == LINUX_SYS_PREADV || number == LINUX_SYS_PWRITEV ||
        number == LINUX_SYS_PREADV2 || number == LINUX_SYS_PWRITEV2 ||
        number == LINUX_SYS_SENDFILE || number == LINUX_SYS_COPY_FILE_RANGE ||
        number == LINUX_SYS_SENDTO || number == LINUX_SYS_RECVFROM ||
        number == LINUX_SYS_SENDMSG || number == LINUX_SYS_RECVMSG ||
        number == LINUX_SYS_SENDMMSG || number == LINUX_SYS_RECVMMSG ||
        number == LINUX_SYS_ACCEPT || number == LINUX_SYS_ACCEPT4 ||
        number == LINUX_SYS_BIND || number == LINUX_SYS_CONNECT ||
        number == LINUX_SYS_GETSOCKNAME || number == LINUX_SYS_GETPEERNAME ||
        number == LINUX_SYS_GETSOCKOPT || number == LINUX_SYS_SETSOCKOPT;
    /* Metadata, directory and size operations can also wait for backing I/O.
     * Hold their OFD before the first callback, exactly as scalar data I/O. */
    if (number == LINUX_SYS_RT_SIGRETURN) return 0;
    if (task && (task->syscall_file || task->syscall_pty.used) &&
        (!file_io || task->syscall_fd != fd || task->syscall_file_number != number))
        task_release_syscall_file(task);
    /* An unrelated suspended call must retire before eligibility is checked:
     * its old OFD can have the same numeric fd as a newly opened module file.
     * A genuine finit retry retains the original object across close/reuse. */
    if (number == LINUX_SYS_FINIT_MODULE) {
        int rc=syscall_module_file_prepare((uint64_t)(uint32_t)fd,arg2);
        if (rc) return rc;
    }
    if (!task || !file_io || task->syscall_file || task->syscall_pty.used) return 0;
    struct task_file *file = task_file_for_fd(task, fd);
    if (file) {
        task->syscall_file = task_file_get(file);
        if (!task->syscall_file) return -RELIEFOS_ENOMEM;
        task->syscall_fd = fd;
        task->syscall_file_number = (uint32_t)number;
    } else if (task_pty_fd_for_fd(task, fd) || task_pty_stream_for_fd(task, fd) >= 0) {
        struct task_pty_fd *entry;
        int ret = task_pty_ensure_fd(task, fd, &entry);
        if (ret) return ret;
        task->syscall_pty = *entry;
        ++entry->description->references;
        task->syscall_fd = fd;
        task->syscall_file_number = (uint32_t)number;
    }
    return 0;
}

/** @brief Check current private-MM user pages without faulting or allocating.
 * @param task Current task pinned by execution read ownership.
 * @param address User buffer address. @param length Bounded bytes to copy.
 * @param writable True for a destination, false for an input buffer.
 * @return True only when every page is already accessible with the needed
 * permission. Missing pages and COW use the ordinary faultable path.
 */
static bool syscall_buffer_resident(struct task *task, uint64_t address,
                                      uint32_t length, bool writable)
{
    for (uint64_t page = address & ~4095ULL, end = address + length;
         length && page < end; page += 4096u) {
        if (!address_space_user_page_copyable(sched_task_as(task), page, writable)) return false;
    }
    return true;
}

/** @brief Admit a PID query, ready pipe I/O, a null write or a monotonic snapshot.
 * @param frame Current syscall frame, changed only after completing the call.
 * @param resume Required output; NULL retains ordinary return scheduling.
 * @return True after completing the call, false without modifying user bytes.
 * The reader gate pins the task, private MM, descriptor/OFD and pipe ring
 * against close, resizing and reclaim. Per-pipe locks serialize data only;
 * missing pages, I/O with shared MM, tracing and suspended calls retain the
 * full dispatcher. Queued writers reject admission to preserve forward progress.
 * Watched pipefs inodes use the writer to deliver notifications. No user
 * fault, allocation or provider callback is allowed under the reader.
 */
static bool syscall_try_shared(struct trap_frame *frame, struct task **resume)
{
    bool writing = frame->rax == LINUX_SYS_WRITE;
    bool clock = frame->rax == LINUX_SYS_CLOCK_GETTIME &&
                 (int32_t)frame->rdi == LINUX_CLOCK_MONOTONIC;
    bool identity = frame->rax == LINUX_SYS_GETPID || frame->rax == LINUX_SYS_GETTID;
    if (!writing && !clock && !identity && frame->rax != LINUX_SYS_READ) return false;
    uint64_t flags;
    if (!kernel_execution_try_read_lock_scoped_irqsave(&flags,
            lock_profile_syscall_scope(frame->rax))) return false;
    bool completed = false;
    struct task *task = sched_current_task();
    if (!task || task->kind != TASK_KIND_USER || task->state != TASK_RUNNING ||
        task->running_cpu != smp_current_cpu() || (task->shared_mm && !identity) ||
        task->ptrace_tracer_pid || task->ptrace_syscall || task->ptrace_stopped ||
        (sched_task_pending(task) & (1ULL << (LINUX_SIGKILL - 1))) ||
        (task->flags & TASK_FLAG_PENDING_LOAD) || task->syscall_file || task->syscall_pty.used ||
        task->restart_syscall || task->fifo_open_file || task->waiting_queue ||
        task->sysv_sem.ops || task->sysv_msg.queue || task->transfer_io || task->vector_io ||
        task->lookup_scope.armed || syscall_trace_task(task)) goto out;
#ifdef CONFIG_SWAP
    if (sched_exec_staged(task)) goto out;
#endif
#ifdef CONFIG_SECCOMP_FILTER
    /* This reader cannot queue signals or retire tasks. In particular, inspect
     * seccomp state under the gate shared with TSYNC and fork publication. */
    if (seccomp_active(task)) goto out;
#endif
    uint64_t address = frame->rsi;
    uint64_t count = identity ? 0 : clock ? sizeof(struct linux_timespec) : frame->rdx;
    if (count && (address < RELIEFNT_USER_BASE || address >= RELIEFNT_USER_TOP ||
                  count > RELIEFNT_USER_TOP - address)) goto out;
    int64_t result;
    if (identity) {
        result = frame->rax == LINUX_SYS_GETPID ? pid_namespace_tgid_nr(task, task->pid_ns) :
                                                pid_namespace_task_nr(task, task->pid_ns);
    } else if (clock) {
        struct linux_timespec value;
        if (!syscall_buffer_resident(task, address, sizeof(value), true)) goto out;
        /* Reuse the syscall clock's locked snapshot and monotonic floor on
         * machines whose vDSO must fall back to the kernel. */
        result = time_clock_get(LINUX_CLOCK_MONOTONIC, &value);
        if (!result) *(struct linux_timespec *)(uintptr_t)address = value;
    } else {
        struct task_file *file = task_file_for_fd(task, (int32_t)frame->rdi);
        if (!file || (file->flags & TASK_FILE_FLAG_PATH) || file->character_file) goto out;
        if (file->flags & TASK_FILE_FLAG_PIPE) {
            if (file->path_ref.mount && (!(file->node.flags & STORAGE_NODE_FLAG_PIPEFS) ||
                fsnotify_pipe_io_watched(&file->node))) goto out;
            uint32_t length = count > 32768u ? 32768u : (uint32_t)count;
            int transferred;
            if (!syscall_buffer_resident(task, address, length, !writing) ||
                !task_pipe_try_io(file, (void *)(uintptr_t)address, length, writing, &transferred))
                goto out;
            result = transferred;
        } else {
            if (!writing || !(file->flags & TASK_FILE_FLAG_DEV_NULL) ||
                !file_can_write(file)) goto out;
            /* Discard the bytes without accessing the user buffer. */
            result = (int)(count > LINUX_MAX_RW_COUNT ? LINUX_MAX_RW_COUNT : count);
        }
        if (writing) {
            task->proc_write_chars += (uint64_t)result;
            ++task->proc_write_calls;
        } else {
            task->proc_read_chars += (uint64_t)result;
            ++task->proc_read_calls;
        }
    }
    frame->rax = (uint64_t)result;
    *resume = NULL;
    if (sched_try_resume_current_user_frame(frame)) {
        *resume = task;
        arch_set_user_fs(task->fs_base);
    }
    completed = true;
out:
    kernel_execution_read_unlock_irqrestore(flags);
    return completed;
}

/** @brief Execute one syscall already admitted while the writer is held.
 * @param calling_task Current task pinned by execution ownership, nullable.
 * @param frame Active or scheduler-owned frame at the post-syscall IP.
 * @return True when its result/context is ready, false when it must park or
 * retire. Preserves OFDs and operand snapshots only for kernel-owned waits.
 * Clone and traced stops capture live GS before it is inherited or exposed.
 */
static bool syscall_execute_locked(struct task *calling_task, struct trap_frame *frame)
{
    uint64_t number = frame->rax;
    int64_t result;
    int restored_signal_frame = 0;
    int eagain_from_nonblocking = 0;
    bool trace = syscall_trace_task(calling_task);
    if (calling_task && (calling_task->ptrace_syscall || number == LINUX_SYS_CLONE ||
        number == LINUX_SYS_CLONE3 || number == LINUX_SYS_FORK || number == LINUX_SYS_VFORK))
        arch_capture_user_gs(calling_task);
    if (ptrace_syscall_enter(calling_task, frame)) return false;
    if (trace) console_info("[syscall-trace] pid=%u nr=%llu args=%llx,%llx,%llx,%llx,%llx,%llx\n",
        calling_task->pid, (unsigned long long)number,
        (unsigned long long)frame->rdi, (unsigned long long)frame->rsi,
        (unsigned long long)frame->rdx, (unsigned long long)frame->r10,
        (unsigned long long)frame->r8, (unsigned long long)frame->r9);
    if (calling_task && number != LINUX_SYS_RT_SIGRETURN) {
        if (calling_task->sysv_sem.ops && calling_task->sysv_sem.number != number)
            task_sysv_sem_cancel(calling_task);
        if (calling_task->sysv_msg.queue && calling_task->sysv_msg.number != number)
            task_sysv_msg_cancel(calling_task);
        if (calling_task->fifo_open_file && number != LINUX_SYS_OPEN && number != LINUX_SYS_OPENAT && number != LINUX_SYS_OPENAT2)
            task_fifo_cancel(calling_task);
        calling_task->restart_syscall = 0;
        /* sigaltstack must inspect the live user SP, not the last timer frame. */
        calling_task->frame.rsp = frame->rsp;
    }
#ifdef CONFIG_SWAP
    task_socket_stage_enter(calling_task,frame);
#endif
    task_transfer_enter(calling_task,frame);
    task_vector_enter(calling_task,frame);
    bool wait_pidfd = number == LINUX_SYS_WAITID && (uint32_t)frame->rdi == LINUX_P_PIDFD;
    int pin_error=task_begin_syscall_io(calling_task,number,
        (int32_t)(number==LINUX_SYS_MMAP ? frame->r8 : wait_pidfd ? frame->rsi :
                  number==LINUX_SYS_WAITID ? (uint64_t)-1 : frame->rdi),
        number==LINUX_SYS_MMAP ? frame->r10 :
        number==LINUX_SYS_FCNTL ? frame->rsi : frame->rdx);
    task_lookup_scope_begin(calling_task,frame);
#ifdef CONFIG_FUSE_FS
    fuse_syscall_begin(calling_task);
#endif
    uint64_t storage_generation=storage_wait_begin();
    storage_set_io_async_context(true);
    if (pin_error) {
        result = pin_error;
    } else if (number == LINUX_SYS_RT_SIGRETURN) {
        struct task *task = sched_current_task();
        result = task ? kernel_signal_rt_sigreturn(task, frame) : -RELIEFOS_EPERM;
        restored_signal_frame = result >= 0;
    } else if (number == LINUX_SYS_CLONE) {
        /* Legacy clone() only consumes the low 32 flag bits; Linux silently
         * ignores the upper half rather than returning EINVAL. */
        result = syscall_clone_prepared(frame, (uint32_t)frame->rdi, frame->rsi,
                                     frame->rdx, frame->r10, frame->r8);
    } else if (number == LINUX_SYS_CLONE3) {
        result = syscall_clone3(frame, frame->rdi, frame->rsi);
    } else if (number == LINUX_SYS_VFORK) {
        result = sched_vfork_current(frame);
    } else if (number == LINUX_SYS_FORK) {
        result = sched_fork_current(frame);
    } else {
        result = RELIEFOS_SYSCALL_FRAME_DISPATCH(calling_task, number,
                                       frame->rdi,
                                       frame->rsi,
                                       frame->rdx,
                                       frame->r10,
                                       frame->r8,
                                       frame->r9);
    }
#ifdef CONFIG_SWAP
    if ((number==LINUX_SYS_OPEN || number==LINUX_SYS_OPENAT) &&
        result==KERNEL_SYSCALL_OPEN_PATH_RECLAIM) {
        result=syscall_open_path_reclaim(calling_task,frame);
        if(!result) {
            result=RELIEFOS_SYSCALL_FRAME_DISPATCH(calling_task,number,
                frame->rdi,frame->rsi,frame->rdx,frame->r10,frame->r8,frame->r9);
            if(result==KERNEL_SYSCALL_OPEN_PATH_RECLAIM)
                result=KERNEL_SYSCALL_SWAP_CONTENDED;
        }
    }
    if (number==LINUX_SYS_READ && result==KERNEL_SYSCALL_REGULAR_READ_RECLAIM) {
        result=syscall_regular_read_reclaim(calling_task,frame);
        if (result==KERNEL_SYSCALL_REGULAR_READ_RECLAIM)
            result=KERNEL_SYSCALL_SWAP_CONTENDED;
    }
    if (number==LINUX_SYS_MINCORE && result==KERNEL_SYSCALL_MINCORE_RECLAIM) {
        result=syscall_mm_mincore_reclaim(calling_task,frame);
        /* At most one reclaim batch per entry. A later output page retries
         * from the retained scalar continuation on a future timer tick. */
        if (result==KERNEL_SYSCALL_MINCORE_RECLAIM)
            result=KERNEL_SYSCALL_SWAP_CONTENDED;
    }
#endif
#ifdef CONFIG_FUSE_FS
    if (fuse_syscall_end(calling_task,result==-RELIEFOS_EAGAIN)) result=KERNEL_SYSCALL_BLOCKED;
#endif
    bool module_file_io_retry=number==LINUX_SYS_FINIT_MODULE && result==MODULE_FILE_IO_RETRY;
    bool mmap_file_io_retry=number==LINUX_SYS_MMAP && result==KERNEL_MMAP_FILE_IO_RETRY;
    bool path_retry=number==LINUX_SYS_OPENAT2 && result==KERNEL_SYSCALL_PATH_RETRY;
    bool prerequisite_retry=result==KERNEL_SYSCALL_SWAP_CONTENDED ||
                            result==KERNEL_SYSCALL_UNIX_CONNECT_IO_WAIT;
    bool exec_commit_retry=result==KERNEL_SYSCALL_EXEC_COMMIT_WAIT;
    if (result==KERNEL_SYSCALL_EXEC_FATAL) {
        storage_set_io_async_context(false);
        return false;
    }
    if(module_file_io_retry) result=-RELIEFOS_EAGAIN;
    if(mmap_file_io_retry) result=-RELIEFOS_EAGAIN;
    if(prerequisite_retry) result=-RELIEFOS_EAGAIN;
    if(exec_commit_retry) result=-RELIEFOS_EAGAIN;
    if(path_retry) result=-LINUX_EAGAIN;
    if ((number == LINUX_SYS_EXECVE || number == LINUX_SYS_EXECVEAT) && result == 0 && calling_task) {
        *frame = calling_task->frame;
        /* The fresh image frame is not a SYSCALL stub frame; drop the
         * SYSRET-eligible marker so the return keeps live rcx/r11 intact. */
        frame->error = 0;
        restored_signal_frame = 1;
    }
    if (trace) console_info("[syscall-trace] pid=%u nr=%llu result=%lld\n",
        calling_task->pid, (unsigned long long)number, (long long)result);
    eagain_from_nonblocking =
        path_retry || (result == -RELIEFOS_EAGAIN &&
        syscall_eagain_is_nonblocking_device(sched_current_task(),number,frame->rdi));
    if (result==-LINUX_EAGAIN && fuse_daemon_replied_eagain(calling_task))
        eagain_from_nonblocking=1;
    if (prerequisite_retry || exec_commit_retry) eagain_from_nonblocking = 0;
    /* Memory quota, provider and checked-prefault EAGAINs are final errors.
     * A separate mmap marker keeps the existing file-metadata retry intact. */
    if (result == -RELIEFOS_EAGAIN && !prerequisite_retry &&
        (number == LINUX_SYS_SWAPON || number == LINUX_SYS_SWAPOFF ||
         number == LINUX_SYS_GETRANDOM ||
         number == LINUX_SYS_TIMER_CREATE ||
         number == LINUX_SYS_MLOCK || number == LINUX_SYS_MLOCK2 ||
         number == LINUX_SYS_MREMAP || (number == LINUX_SYS_MMAP && !mmap_file_io_retry)))
        eagain_from_nonblocking = 1;
    if (result == -LINUX_EAGAIN && calling_task && calling_task->syscall_file &&
        calling_task->syscall_file->kind == TASK_FILE_KIND_SIGNALFD) eagain_from_nonblocking = 1;
    if (!prerequisite_retry && (number == LINUX_SYS_FUTEX || number == LINUX_SYS_FUTEX_WAIT ||
         number == LINUX_SYS_FUTEX_WAITV ||
         number == LINUX_SYS_RT_SIGQUEUEINFO || number == LINUX_SYS_RT_TGSIGQUEUEINFO ||
         number == LINUX_SYS_RT_SIGTIMEDWAIT ||
         number == LINUX_SYS_MSGSND ||
         number == LINUX_SYS_SEMOP || number == LINUX_SYS_SEMTIMEDOP ||
         number == LINUX_SYS_TKILL || number == LINUX_SYS_TGKILL ||
         number == __NR_pidfd_send_signal || wait_pidfd ||
         number == LINUX_SYS_SENDMMSG || number == LINUX_SYS_RECVMMSG ||
         number == LINUX_SYS_FUTEX_REQUEUE || number == LINUX_SYS_CLONE ||
         number == LINUX_SYS_CLONE3 || number == LINUX_SYS_FORK ||
         number == LINUX_SYS_VFORK) && result == -RELIEFOS_EAGAIN) {
        eagain_from_nonblocking = 1;
    }
    /* A deferred RLIMIT_NPROC exec rejection is final, unlike storage I/O. */
    if ((number == LINUX_SYS_EXECVE || number == LINUX_SYS_EXECVEAT) && result == -RELIEFOS_EAGAIN &&
        calling_task && calling_task->nproc_exceeded)
        eagain_from_nonblocking = 1;
    if (number == LINUX_SYS_FCNTL &&
        ((uint32_t)frame->rsi == LINUX_F_SETLK || (uint32_t)frame->rsi == LINUX_F_OFD_SETLK) &&
        result == -RELIEFOS_EAGAIN)
        eagain_from_nonblocking = 1;
    /* A framebuffer mode change can reject an active display transition. */
    if (number == LINUX_SYS_IOCTL && result == -RELIEFOS_EAGAIN &&
        (uint32_t)frame->rsi == FBIOPUT_VSCREENINFO)
        eagain_from_nonblocking = 1;
    /* LOCK_NB conflicts are final even on blocking, readonly descriptions.
     * EWOULDBLOCK aliases EAGAIN; retrying it here deadlocks session readers
     * while the PAM owner correctly keeps its marker locked. */
    if (number == LINUX_SYS_FLOCK && ((uint32_t)frame->rsi & RELIEFOS_FLOCK_NB) &&
        result == -RELIEFOS_EWOULDBLOCK)
        eagain_from_nonblocking = 1;
    /* A module's external users must release it from userspace. Rewinding
     * delete_module on EWOULDBLOCK would park the very owner that must close
     * its device or mapping, because Linux aliases that error to EAGAIN. */
    /* Initializers may also return a final Linux EAGAIN after side effects and
     * rollback. Only the explicit pre-init file token is restartable; never
     * replay a module initializer to satisfy the legacy storage retry path. */
    if ((number==LINUX_SYS_INIT_MODULE || number==LINUX_SYS_FINIT_MODULE ||
         number==LINUX_SYS_DELETE_MODULE) && result==-RELIEFOS_EWOULDBLOCK &&
        !module_file_io_retry)
        eagain_from_nonblocking = 1;
    if (result == -RELIEFOS_EAGAIN && calling_task && calling_task->socket_io_timed &&
        calling_task->socket_io_deadline <= time_ticks()) eagain_from_nonblocking = 1;
    if (result == -RELIEFOS_EAGAIN &&
        (((number == LINUX_SYS_SENDMSG || number == LINUX_SYS_RECVMSG) && (frame->rdx & 0x40)) ||
         ((number == LINUX_SYS_SENDTO || number == LINUX_SYS_RECVFROM) && (frame->r10 & 0x40))))
        eagain_from_nonblocking = 1;
    /* A prerequisite wait is never an operation-specific final EAGAIN. */
    if (prerequisite_retry || exec_commit_retry) eagain_from_nonblocking = 0;
    if (result != -RELIEFOS_EAGAIN || eagain_from_nonblocking) {
        storage_release_task_io(sched_current_pid());
    }
    storage_set_io_async_context(false);
    if (exec_commit_retry) {
        /* Do not re-enter any instruction in the old image after exec's
         * irreversible boundary. The selected-task scheduler resumes it. */
        if (calling_task) {
            calling_task->restart_syscall = number + 1;
            sched_sleep_current_until(time_ticks() + 1u);
        }
        return false;
    }

    if (calling_task && result != KERNEL_SYSCALL_BLOCKED &&
        (result != -RELIEFOS_EAGAIN || eagain_from_nonblocking) && !restored_signal_frame) {
        bool reading = number == LINUX_SYS_READ || number == LINUX_SYS_PREAD64 ||
                       number == LINUX_SYS_READV || number == LINUX_SYS_PREADV ||
                       number == LINUX_SYS_PREADV2;
        bool writing = number == LINUX_SYS_WRITE || number == LINUX_SYS_PWRITE64 ||
                       number == LINUX_SYS_WRITEV || number == LINUX_SYS_PWRITEV ||
                       number == LINUX_SYS_PWRITEV2;
        if (reading) {
            if (result > 0)
                calling_task->proc_read_chars += (uint64_t)result;
            ++calling_task->proc_read_calls;
        }
        if (writing) {
            if (result > 0)
                calling_task->proc_write_chars += (uint64_t)result;
            ++calling_task->proc_write_calls;
        }
        /* Linux reports successful vectored and directory reads even at EOF;
         * scalar reads publish ACCESS only when they transferred bytes. */
        bool scalar_access = (number == LINUX_SYS_READ || number == LINUX_SYS_PREAD64) && result > 0;
        bool vector_access = (number == LINUX_SYS_READV || number == LINUX_SYS_PREADV ||
                              number == LINUX_SYS_PREADV2 || number == LINUX_SYS_GETDENTS ||
                              number == LINUX_SYS_GETDENTS64) && result >= 0;
        struct task_file *access_file = calling_task->syscall_file;
        if (access_file && access_file->path_ref.mount &&
            !(access_file->flags & TASK_FILE_FLAG_PATH) && vfs_notify_event) {
            if (scalar_access || vector_access)
                vfs_notify_event(&access_file->path_ref, IN_ACCESS);
            else if (result > 0 && (number == LINUX_SYS_WRITE || number == LINUX_SYS_WRITEV) &&
                     (access_file->flags & TASK_FILE_FLAG_PIPE))
                vfs_notify_event(&access_file->path_ref, IN_MODIFY);
        }
    }
    if (restored_signal_frame) {
        /* sigreturn and successful exec already supplied the user context. */
    } else if (result == KERNEL_SYSCALL_BLOCKED ||
               (result == -RELIEFOS_EAGAIN && !eagain_from_nonblocking)) {
        /* Preserve the rewind position for the signal ABI. The scheduler can
         * resume the admitted invocation after a wake or bounded fallback.
         * Register only after driver locks unwind; the generation closes
         * IRQ-before-sleep on another CPU. */
        frame->rax = number;
        frame->rip -= 2u;
        if (calling_task) calling_task->restart_syscall = number + 1;
        if (result != KERNEL_SYSCALL_BLOCKED)
            storage_wait_sleep(storage_generation);
        return false;
    }
    if (!restored_signal_frame) {
        frame->rax = (uint64_t)result;
    }
    task_release_syscall_file(calling_task);
    if (ptrace_syscall_exit(calling_task)) return false;
    return true;
}

#ifdef CONFIG_SECCOMP_FILTER
/** @brief Continue a parked invocation using only its kernel-owned frame.
 * @param task Scheduler-selected caller; its live MM, GS and FPU are loaded and
 * the outer execution writer is held. A nonzero restart marker identifies the
 * continuation, not a fresh user frame or an interrupted call in a handler.
 * @return True for a completed frame, false for another wait or terminal exit.
 */
bool syscall_resume_parked(struct task *task)
{
    /* The marker and rewound frame were published together by the dispatcher.
     * A caught signal clears the marker before user-mode restart is possible.
     * TSYNC applies to the next real entry, not this admitted invocation. */
    task->frame.rax = task->restart_syscall - 1;
    task->restart_syscall = 0;
    task->frame.rip += 2u;
    task->ptrace_entry_resume = task->ptrace_tracer_pid && task->ptrace_syscall;
    return syscall_execute_locked(task, &task->frame);
}
#endif

/**
 * @brief Admit a native syscall or legacy interrupt under the execution gate.
 * @param frame Validated user entry frame, updated with the result or wait state.
 * @return A task for direct user return, or NULL for scheduling or signal delivery.
 * @note Device/protocol maintenance remains deferred to scheduler service stacks.
 * A direct return also applies any pending exec reset of GS.
 */
struct task *syscall_dispatch_frame(struct trap_frame *frame)
{
    uint64_t lock_flags;
    if (!frame) return NULL;
    sched_account_mode(true);
    struct task *resume = NULL;
    if (syscall_try_shared(frame, &resume)) return resume;
    /* Several storage and GUI services still own global scratch buffers. */
    kernel_execution_lock_scoped_irqsave(&lock_flags, lock_profile_syscall_scope(frame->rax));
    struct task *calling_task = sched_current_task();
    if (calling_task && (calling_task->state == TASK_EXITED || calling_task->ptrace_stopped ||
        (sched_task_pending(calling_task) & (1ULL << (LINUX_SIGKILL - 1))))) goto unlock;
#ifdef CONFIG_SWAP
    /* A committed exec belongs to the scheduler; an old image cannot resume. */
    struct task *committed_task = sched_current_task();
    if (committed_task && sched_exec_staged(committed_task)) {
        userland_exec_cancel(committed_task);
        sched_exit(committed_task->pid, 127);
        goto unlock;
    }
#endif
    input_process_pending();
    if (calling_task && calling_task->state == TASK_EXITED) goto unlock;
#ifdef CONFIG_SECCOMP_FILTER
    if (seccomp_active(calling_task) && !seccomp_admit_syscall(calling_task, frame)) {
        if (calling_task->state == TASK_EXITED) goto unlock;
        /* A synthesized result is final; it cannot request a backend retry
         * or turn ERRNO(0) on execve into an image replacement. */
        task_release_syscall_file(calling_task);
    } else
#endif
    if (!syscall_execute_locked(calling_task, frame)) goto unlock;
    /* Complete an unchanged task's return inside the transaction that already
     * pins its lifetime. The scheduler still checks signals, preemption, CPU
     * ownership, affinity and the frame under scheduler_lock. Drain input
     * arriving during the syscall before that check. Rejected returns keep
     * the full signal/retirement/selection path in the architecture entry. */
    input_process_pending();
    if (sched_try_resume_current_user_frame(frame)) {
        resume = sched_current_task();
        arch_set_user_fs(resume->fs_base);
        if (resume->gs_restore_pending)
            arch_restore_user_gs(resume);
    }
unlock:
    kernel_execution_unlock_irqrestore(lock_flags);
    return resume;
}
