#include <reliefnt/kmsg.h>
#include "../internal.h"
#include <reliefnt/swap.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/netlink.h>

/** @brief Identify INET datagrams which must retain whole-message semantics.
 * @param file Borrowed pinned OFD, nullable. @return True for UDP, raw or netlink. */
static bool scalar_inet_datagram(const struct task_file *file)
{
    return file && (file->flags & TASK_FILE_FLAG_SOCKET_INET) &&
        (file->kind == TASK_FILE_KIND_UDP || file->kind == TASK_FILE_KIND_PACKET ||
         file->kind == TASK_FILE_KIND_NETLINK);
}

/** @brief Identify a scalar buffer consumed by the staged regular-I/O path.
 * @param file Borrowed admitted descriptor, nullable. @return True for an
 * ordinary file or genuine block node; special devices keep their own checks.
 */
static bool scalar_staged_file(const struct task_file *file)
{
    if (!file || file->character_file || file->kind == TASK_FILE_KIND_SIGNALFD ||
        (file->flags & (TASK_FILE_FLAG_PIPE | TASK_FILE_FLAG_SOCKET_UNIX |
                        TASK_FILE_FLAG_SOCKET_INET | TASK_FILE_FLAG_EVENTFD |
                        TASK_FILE_FLAG_TIMERFD | TASK_FILE_FLAG_DEV_SHM))) return false;
    if (file->flags & TASK_FILE_FLAG_DEV_NODE) return (file->flags & TASK_FILE_FLAG_DEV_BLOCK) != 0;
    return file->node.type == RELIEFOS_FS_TYPE_FILE;
}

/** @brief Check a declared scalar range without faulting any page.
 * @param address First user byte. @param count Original syscall count.
 * @return True for an empty request or a nonwrapping user-aperture range.
 * The original count is checked before provider-specific transfer caps.
 */
static bool scalar_address_valid(uint64_t address,uint64_t count)
{
    return !count || (address>=RELIEFNT_USER_BASE && address<RELIEFNT_USER_TOP &&
                      count<=RELIEFNT_USER_TOP-address);
}

/** @brief Prepare a bounded synchronous scalar operand before provider entry.
 * @param task Current syscall owner. @param file Admitted OFD, nullable for
 * an implicit PTY. @param address User address. @param count Requested bytes.
 * @param writing True for input. @return Zero, EFAULT, or private contention.
 * Pipe and shared-memory callbacks consume at most 32 KiB, PTY and INET use
 * their existing smaller slice, and eventfd/timerfd consume one word. Shared
 * memory checks its full original provider extent for seals before writing.
 * A matching readiness wait is removed
 * before the timed prerequisite wait and is re-established by the backend on
 * retry. No DMA command or retained user pointer belongs to these callbacks.
 * Other provider classes retain their existing validation until separately
 * audited; ordinary files use their own owned staging path.
 */
static int scalar_prepare_user(struct task_struct *task,const struct task_file *file,
                               uint64_t address,uint64_t count,bool writing)
{
    if(!scalar_address_valid(address,count))return -RELIEFOS_EFAULT;
    if (scalar_staged_file(file)) return 0;
#ifdef CONFIG_FUSE_FS
    /* FUSE prefaults exactly one frame before consuming it. */
    if (file && file->fuse_connection) return 0;
#endif
    /* Character drivers validate only the bytes actually consumed by their operations. */
    if (file && file->character_file) return 0;
    uint64_t size=count;
    bool bounded=!file || (file->flags & (TASK_FILE_FLAG_PIPE | TASK_FILE_FLAG_SOCKET_INET
#ifdef CONFIG_SWAP
                                           | TASK_FILE_FLAG_DEV_SHM
#endif
                                           ));
#ifdef CONFIG_SWAP
    if(file && (file->flags & TASK_FILE_FLAG_DEV_SHM))size=(uint32_t)count;
#endif
    /* These read counts are capacities: only the returned counter is touched.
     * eventfd writes still require an exact uint64_t, as Linux does. */
    if (file && (file->flags & (TASK_FILE_FLAG_EVENTFD | TASK_FILE_FLAG_TIMERFD)) &&
        (count == sizeof(uint64_t) || (!writing && count > sizeof(uint64_t))))
        bounded=true;
    if (bounded) {
        uint64_t limit=file && (file->flags & (TASK_FILE_FLAG_PIPE | TASK_FILE_FLAG_DEV_SHM)) ? 32768u :
                       file && (file->flags & (TASK_FILE_FLAG_EVENTFD | TASK_FILE_FLAG_TIMERFD)) ? 8u :
                       RELIEFOS_FS_IO_SLICE_BYTES;
        if(size>limit)size=limit;
        int rc=swap_prepare_user_range(task,address,size,!writing);
        if(rc==SWAP_STORAGE_CONTENDED) {
            if(task && task->waiting_queue)kernel_wait_queue_remove(task->waiting_queue,task);
            return KERNEL_SYSCALL_SWAP_CONTENDED;
        }
        if(rc<0)return -RELIEFOS_EFAULT;
    }
    return (writing ? user_range_ok(address,size) : user_range_writable(address,size)) ?
           0 : -RELIEFOS_EFAULT;
}


/**
 * @brief Run the shared write backend without unrelated legacy syscall locals.
 * @param a0 Descriptor number; entry may already pin its open description.
 * @param a1 User buffer, validated by the backend before accessing its bytes.
 * @param a2 Requested byte count; null writes accept up to Linux MAX_RW_COUNT.
 * @return Accepted byte count, negative errno, or internal blocking/retry result.
 * Null writes discard the full capped request without accessing its bytes.
 * Namespace handles are never writable, even for empty requests.
 * Ordinary writes use the actual OFD provider independently of display text;
 * network datagrams use the staged socket send path as one complete message;
 * entry owns its lifetime through waits under execution ownership, without
 * graph/module locks spanning provider callbacks.
 */
int64_t syscall_io_write(uint64_t a0, uint64_t a1, uint64_t a2)
{
    struct task_struct *task = sched_current_task();
    struct task_file *signal_file = task_file_for_io(task, (int32_t)a0);
    if (signal_file && (signal_file->flags & TASK_FILE_FLAG_PATH)) return -RELIEFOS_EBADF;
    if (signal_file && (signal_file->kind == TASK_FILE_KIND_SIGNALFD ||
                        signal_file->kind == TASK_FILE_KIND_PIDFD)) return -LINUX_EINVAL;
    if (signal_file && signal_file->kind == TASK_FILE_KIND_INOTIFY) return -LINUX_EBADF;
#ifdef CONFIG_SWAP
    if(signal_file && (signal_file->flags & TASK_FILE_FLAG_SOCKET_UNIX)) {
        if(!scalar_address_valid(a1,a2))return -RELIEFOS_EFAULT;
        uint32_t request=a2>0x7ffff000u ? 0x7ffff000u : (uint32_t)a2;
        return task_socket_send_user(task,signal_file,a1,request);
    }
#endif
    if (scalar_inet_datagram(signal_file))
        return syscall_socket_dispatch(LINUX_SYS_SENDTO, a0, a1, a2, 0, 0, 0);
    int prep=scalar_prepare_user(task,signal_file,a1,a2,true);
    if(prep)return prep;
    {
        struct task_file *pipe_file = task_file_for_io(task, (int)a0);
        if (pipe_file && (pipe_file->flags & TASK_FILE_FLAG_PIPE)) {
            uint32_t request = a2 > 32768u ? 32768u : (uint32_t)a2;
            return vfs_write(&pipe_file->filp, (const char *)(uintptr_t)a1, request, NULL);
        }
        if (pipe_file && (pipe_file->flags & TASK_FILE_FLAG_SOCKET_UNIX)) {
            uint32_t request = a2 > 0x7ffff000 ? 0x7ffff000 : (uint32_t)a2;
            if (!user_range_ok(a1, request)) return -RELIEFOS_EFAULT;
            int ret = task_socket_write(pipe_file, (const void *)(uintptr_t)a1, request);
            if (ret == -RELIEFOS_EPIPE) sched_signal_user_task(task->pid, 13);
            return ret;
        }
        if (pipe_file && (pipe_file->flags & TASK_FILE_FLAG_SOCKET_INET)) {
            uint32_t request = a2 > RELIEFOS_FS_IO_SLICE_BYTES ? RELIEFOS_FS_IO_SLICE_BYTES : (uint32_t)a2;
            if (!user_range_ok(a1, request)) return -RELIEFOS_EFAULT;
            return task_inet_write(pipe_file, (const void *)(uintptr_t)a1, request);
        }
    }
    struct task_file *file = task_file_for_io(task, (int)a0);
    if (!file) {
        return -RELIEFOS_EBADF;
    }
    if (task_file_is_anon(file))
        return vfs_write(&file->filp, (const char __user *)(uintptr_t)a1, a2, &file->filp.f_pos);
    if(file->character_file) {
        if(!file_can_write(file))return -RELIEFOS_EBADF;
#ifdef CONFIG_FUSE_FS
        if (file->fuse_connection)
            return character_file_write(file->character_file,task,file,(const void *)(uintptr_t)a1,a2);
#endif
        return character_file_write(file->character_file,task,file,(const void *)(uintptr_t)a1,
                                     a2 > MAX_RW_COUNT ? MAX_RW_COUNT : a2);
    }
    if (file->flags & TASK_FILE_FLAG_EVENTFD) {
        uint64_t value;
        if (a2 != sizeof(uint64_t)) return -RELIEFOS_EINVAL;
        value = *(const uint64_t *)(uintptr_t)a1;
        if (value == UINT64_MAX) return -RELIEFOS_EINVAL;
        uint64_t old = __atomic_load_n(&file->aux, __ATOMIC_RELAXED);
        do {
            if (old >= UINT64_MAX - value) return -RELIEFOS_EAGAIN;
        } while (!__atomic_compare_exchange_n(&file->aux, &old, old + value, false,
                                               __ATOMIC_RELEASE, __ATOMIC_RELAXED));
        __atomic_add_fetch(&file->eventfd_read_generation, 1, __ATOMIC_RELEASE);
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_FILE, (uintptr_t)file, POLLIN);
        return sizeof(uint64_t);
    }
    if (file->flags & TASK_FILE_FLAG_DEV_SHM) {
#ifdef CONFIG_SWAP
        uint32_t request=(uint32_t)a2;
        int rc=task_shm_write_admit(file,request);if(rc)return rc;
        if(request>32768u)request=32768u;
        return task_shm_write(file,(const void *)(uintptr_t)a1,request);
#else
        if (a2 && !user_range_ok(a1, a2)) return -RELIEFOS_EFAULT;
        return task_shm_write(file, (const void *)(uintptr_t)a1, (uint32_t)a2);
#endif
    }
    if (file->flags & TASK_FILE_FLAG_DEV_NODE) {
        if (!file_can_write(file)) return -RELIEFOS_EBADF;
        if (file->flags & TASK_FILE_FLAG_DEV_BLOCK) {
            /* open(2) checked device DAC; the writable descriptor authorizes I/O. */
            return syscall_regular_io(task,file,a1,a2,0,true,false);
        }
        return -EBADF;
    }
    if (!file_can_write(file)) {
        return -RELIEFOS_EBADF;
    }
    if (file->node.type == RELIEFOS_FS_TYPE_DIR) {
        return -RELIEFOS_EISDIR;
    }
    if (file->node.type != RELIEFOS_FS_TYPE_FILE) {
        return -RELIEFOS_EBADF;
    }
    return syscall_regular_io(task, file, a1, a2, 0, true, false);
}

/**
 * @brief Run the shared read backend, preserving network datagram boundaries.
 * @param a0 Descriptor number; entry may already pin its open description.
 * @param a1 User buffer, validated by the backend before accessing its bytes.
 * @param a2 Requested byte count, subject to each backend's existing limits.
 * @return Byte count, negative errno (including EISDIR for directories), or
 * internal retry. Namespace handles reject even empty reads before buffer
 * validation. Ordinary reads use the actual OFD provider/open capture;
 * diagnostic paths never select an inode. Entry owns the OFD through waits,
 * under execution ownership without graph/module locks across callbacks.
 */
int64_t syscall_io_read(uint64_t a0, uint64_t a1, uint64_t a2)
{
    /* Standalone scalar-I/O fixtures may omit the anonymous inotify provider. */
    extern int64_t task_inotify_read(struct task_struct *, struct task_file *, uint64_t, uint64_t) __attribute__((weak));
    struct task_struct *task = sched_current_task();
    struct task_file *file;
    file = task_file_for_io(task, (int32_t)a0);
    if (file && (file->flags & TASK_FILE_FLAG_PATH)) return -RELIEFOS_EBADF;
    if (file && file->kind == TASK_FILE_KIND_PIDFD) return -LINUX_EINVAL;
    if (file && file->kind == TASK_FILE_KIND_SIGNALFD) return task_signalfd_read(task, file, a1, a2);
    if (file && file->kind == TASK_FILE_KIND_INOTIFY)
        return task_inotify_read ? task_inotify_read(task, file, a1, a2) : -RELIEFOS_ENOSYS;
    if (file && (file->node.flags & STORAGE_NODE_FLAG_PROC_KMSG)) {
        if (!file_can_read(file)) return -LINUX_EBADF;
        if (!scalar_address_valid(a1, a2)) return -LINUX_EFAULT;
        size_t count = a2 > RELIEFOS_FS_IO_SLICE_BYTES ? RELIEFOS_FS_IO_SLICE_BYTES : (size_t)a2;
        return printk_stream_read_user(task, a1, count, (file->flags & LINUX_O_NONBLOCK) != 0);
    }
#ifdef CONFIG_SWAP
    if(file && (file->flags & TASK_FILE_FLAG_SOCKET_UNIX)) {
        if(!scalar_address_valid(a1,a2))return -RELIEFOS_EFAULT;
        uint32_t request=a2>RELIEFOS_FS_IO_SLICE_BYTES?RELIEFOS_FS_IO_SLICE_BYTES:(uint32_t)a2;
        return task_socket_receive_user(task,file,a1,request,0,0,0);
    }
#endif
    if (scalar_inet_datagram(file)) {
        if (!a2) return 0;
        return syscall_socket_dispatch(LINUX_SYS_RECVFROM, a0, a1, a2, 0, 0, 0);
    }
    int prep=scalar_prepare_user(task,file,a1,a2,false);
    if(prep)return prep;
    if (file && task_file_is_anon(file))
        return vfs_read(&file->filp, (char __user *)(uintptr_t)a1, a2, &file->filp.f_pos);
    if(file && file->character_file) {
        if(!file_can_read(file))return -RELIEFOS_EBADF;
#ifdef CONFIG_FUSE_FS
        if (file->fuse_connection)
            return character_file_read(file->character_file,task,file,(void *)(uintptr_t)a1,a2);
#endif
        uint32_t count=a2>RELIEFOS_FS_IO_SLICE_BYTES ? RELIEFOS_FS_IO_SLICE_BYTES : (uint32_t)a2;
        return character_file_read(file->character_file,task,file,(void *)(uintptr_t)a1,count);
    }
    {
        struct task_file *pipe_file = task_file_for_io(task, (int)a0);
        if (pipe_file && (pipe_file->flags & TASK_FILE_FLAG_PIPE)) {
            uint32_t request = a2 > 32768u ? 32768u : (uint32_t)a2;
            return vfs_read(&pipe_file->filp, (char *)(uintptr_t)a1, request, NULL);
        }
        if (pipe_file && (pipe_file->flags & TASK_FILE_FLAG_SOCKET_UNIX)) {
            uint32_t request = a2 > RELIEFOS_FS_IO_SLICE_BYTES ? RELIEFOS_FS_IO_SLICE_BYTES : (uint32_t)a2;
            if (!user_range_ok(a1, request)) return -RELIEFOS_EFAULT;
            return task_socket_read(pipe_file, (void *)(uintptr_t)a1, request);
        }
        if (pipe_file && (pipe_file->flags & TASK_FILE_FLAG_SOCKET_INET)) {
            uint32_t request = a2 > RELIEFOS_FS_IO_SLICE_BYTES ? RELIEFOS_FS_IO_SLICE_BYTES : (uint32_t)a2;
            if (!user_range_ok(a1, request)) return -RELIEFOS_EFAULT;
            return task_inet_read(pipe_file, (void *)(uintptr_t)a1, request);
        }
    }
    file = task_file_for_io(task, (int)a0);
    if (!file) {
        return -RELIEFOS_EBADF;
    }
    if (file->flags & TASK_FILE_FLAG_EVENTFD) {
        uint64_t value;
        if (a2 < sizeof(uint64_t)) return -RELIEFOS_EINVAL;
        uint64_t old = __atomic_load_n(&file->aux, __ATOMIC_ACQUIRE);
        do {
            if (!old) return -RELIEFOS_EAGAIN;
            value = file->aux2 ? 1 : old;
        } while (!__atomic_compare_exchange_n(&file->aux, &old, old - value, false,
                                               __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
        ++file->eventfd_write_generation;
        *(uint64_t *)(uintptr_t)a1 = value;
        kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_FILE, (uintptr_t)file, POLLOUT);
        return sizeof(uint64_t);
    }
    if (file->flags & TASK_FILE_FLAG_TIMERFD) {
        struct task_timerfd *timer = (struct task_timerfd *)(uintptr_t)file->aux;
        uint64_t value;
        if (a2 < sizeof(uint64_t)) return -RELIEFOS_EINVAL;
        int result = task_timerfd_take(timer, &value);
        if (result > 0) *(uint64_t *)(uintptr_t)a1 = value;
        return result;
    }
    if (file->flags & TASK_FILE_FLAG_DEV_SHM) {
#ifdef CONFIG_SWAP
        uint32_t request=(uint32_t)a2;if(request>32768u)request=32768u;
        return task_shm_read(file,(void *)(uintptr_t)a1,request);
#else
        if (a2 && !user_range_writable(a1, a2)) return -RELIEFOS_EFAULT;
        return task_shm_read(file, (void *)(uintptr_t)a1, (uint32_t)a2);
#endif
    }
    if (file->flags & TASK_FILE_FLAG_DEV_NODE) {
        if (!file_can_read(file)) return -RELIEFOS_EBADF;
        if (file->flags & TASK_FILE_FLAG_DEV_BLOCK) {
            return syscall_regular_io(task,file,a1,a2,0,false,false);
        }
        return -EBADF;
    }
    /* Every ordinary provider, including proc/sysfs, follows its retained
     * inode and optional open-time capture. Linux read(2) never enumerates
     * directories; getdents owns that separate record ABI. */
    if (!file_can_read(file)) return -RELIEFOS_EBADF;
    if (file->node.type == RELIEFOS_FS_TYPE_DIR) return -RELIEFOS_EISDIR;
    if (file->node.type != RELIEFOS_FS_TYPE_FILE) return -RELIEFOS_EBADF;
    return syscall_regular_io(task, file, a1, a2, 0, false, false);
}
