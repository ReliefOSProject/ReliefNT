#include "../internal.h"
/* Standalone ioctl fixtures may omit the anonymous inotify provider. */
extern int64_t task_inotify_fionread(struct task_struct *, const struct task_file *, uint64_t) __attribute__((weak));
#include <reliefnt/swap.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/net_packet.h>
#include <linux/if.h>
#include <linux/socket.h>

/** @brief Prepare one actual fixed ioctl operand before device side effects.
 * @param address User address. @param size Exact bounded length.
 * @param writing True for output. @param fault Original command error.
 * @return Zero, the original error or a private prerequisite-wait marker.
 */
static int legacy_ioctl_prepare(uint64_t address, uint64_t size, bool writing, int fault)
{
#ifdef CONFIG_SWAP
    int rc = swap_prepare_user_range(sched_current_task(), address, size, writing);
    if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    if (rc < 0) return fault;
#else
    (void)address; (void)size; (void)writing; (void)fault;
#endif
    return 0;
}

#define IOCTL_PREPARE(address, size, writing, fault) do { \
    int result_ = legacy_ioctl_prepare((address), (size), (writing), (fault)); \
    if (result_) return result_; \
} while (0)



/**
 * @brief Dispatch an already-normalised syscall within this ABI category.
 * @param number Linux or ReliefOS syscall number selected by the common dispatcher.
 * @param a0 First native ABI argument; pointers remain subject to the original checks.
 * @param a1 Second native ABI argument.
 * @param a2 Third native ABI argument.
 * @param a3 Fourth native ABI argument.
 * @param a4 Fifth native ABI argument.
 * @param a5 Sixth native ABI argument.
 * @return Original result, negative errno, or internal blocking/retry status.
 * @note The caller retains the kernel execution transaction and descriptor pins.
 * UDP IPv6 network controls select the pinned socket's creation network and user owner.
 */
int64_t syscall_legacy_ioctl(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (number == LINUX_SYS_IOCTL) {
        struct task_struct *task = sched_current_task();
        struct task_file *file = task_file_for_io(task, (int)a0);
        if (file && (file->flags & TASK_FILE_FLAG_PIPE)) {
            if ((uint32_t)a1 == FIONREAD) {
                IOCTL_PREPARE(a2, sizeof(int32_t), true, -RELIEFOS_EFAULT);
            }
            return file->filp.f_op->unlocked_ioctl(&file->filp, (uint32_t)a1, a2);
        }
        if (file && file->kind == TASK_FILE_KIND_INOTIFY) {
            if ((uint32_t)a1 == FIONREAD)
                return task_inotify_fionread ? task_inotify_fionread(task, file, a2) : -RELIEFOS_ENOSYS;
            return -LINUX_ENOTTY;
        }
        if (file && file->kind == TASK_FILE_KIND_SIGNALFD) {
            /* Generic ioctl requests have already been handled. */
            return -LINUX_ENOTTY;
        }
        if (file && (file->flags & TASK_FILE_FLAG_SOCKET_UNIX))
            return task_socket_ioctl(file, a1, a2);
        if (file && (file->flags & TASK_FILE_FLAG_SOCKET_INET) && task_inet_family(file) == AF_INET6 &&
            (a1 == SIOCSIFADDR || a1 == SIOCDIFADDR || a1 == SIOCADDRT || a1 == SIOCDELRT))
            return net_ipv6_interface_ioctl(file->kind == TASK_FILE_KIND_UDP ?
                                             task_udp_namespace(file) :
                                             file->kind == TASK_FILE_KIND_PACKET ? task_packet_namespace(file) :
                                             net_socket_namespace((int32_t)file->aux), (uint32_t)a1, a2);
        if (file && (file->flags & TASK_FILE_FLAG_SOCKET_INET))
            return task_net_control(file, (uint32_t)a1, a2);
    }

    return number == LINUX_SYS_IOCTL ? -ENOTTY : -ENOSYS;
}

#undef IOCTL_PREPARE
