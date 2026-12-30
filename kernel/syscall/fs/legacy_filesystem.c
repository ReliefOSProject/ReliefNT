#include "../internal.h"
#include <reliefnt/swap.h>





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
 * Trim authorization requires CAP_SYS_ADMIN in the initial user namespace.
 * Supplementary groups use the caller's user namespace and CAP_SETGID there,
 * with its setgroups policy. User memory is prepared before list publication.
 */
int64_t syscall_legacy_filesystem(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (number == LINUX_SYS_UTIME || number == LINUX_SYS_UTIMES ||
        number == LINUX_SYS_FUTIMESAT || number == LINUX_SYS_UTIMENSAT)
        return syscall_timestamp_object(sched_current_task(),number,a0,a1,a2,a3);

    if (number == LINUX_SYS_OPENAT2) {
        return syscall_openat2(a0, a1, a2, a3);
    }

    if (number == LINUX_SYS_FADVISE64) {
        struct task_struct *task = sched_current_task();
        if ((int64_t)a1 < 0 || (int64_t)a2 < 0) return -RELIEFOS_EINVAL;
        struct task_file *file = task_file_for_fd(task, (int)a0);
        if (!file) return -RELIEFOS_EBADF;
        if (a3 > 5) return -RELIEFOS_EINVAL;
        return 0;
    }

    if (number == LINUX_SYS_READAHEAD) {
        struct task_file *file = task_file_for_fd(sched_current_task(), (int)a0);
        if (!file) return -RELIEFOS_EBADF;
        if ((int64_t)a1 < 0) return -RELIEFOS_EINVAL;
        if (file->node.type != RELIEFOS_FS_TYPE_FILE &&
            !(file->flags & TASK_FILE_FLAG_DEV_BLOCK)) return -LINUX_ESPIPE;
        return 0;
    }

    if (number == LINUX_SYS_SYNC_FILE_RANGE) {
        struct task_file *file = task_file_for_fd(sched_current_task(), (int)a0);
        if (!file) return -RELIEFOS_EBADF;
        if ((int64_t)a1 < 0 || (int64_t)a2 < 0 || (a3 & ~7u)) {
            return -RELIEFOS_EINVAL;
        }
        if (file->node.type != RELIEFOS_FS_TYPE_FILE &&
            !(file->flags & TASK_FILE_FLAG_DEV_BLOCK)) {
            return -RELIEFOS_EINVAL;
        }
        /* Storage writes are synchronous before write(2) returns. Valid
         * Linux wait/write flags therefore complete here without a second
         * backend operation; the descriptor, range and flag contract still
         * applies at the syscall boundary. */
        return 0;
    }

    if (number == LINUX_SYS_GETGROUPS || number == LINUX_SYS_SETGROUPS) {
        struct task_struct *task = sched_current_task();
        int32_t size = (int32_t)a0;
        if (!task) return -RELIEFOS_EPERM;
        if (number == LINUX_SYS_SETGROUPS) {
            if (!task_ns_capable(task, task->user_ns, CAP_SETGID) ||
                !user_namespace_may_setgroups(task->user_ns)) return -RELIEFOS_EPERM;
            if (size < 0 || size > 65536) return -RELIEFOS_EINVAL;
            if (size) {
                uint64_t bytes = (uint64_t)size * sizeof(uint32_t);
                int prep = swap_prepare_user_range(task, a1, bytes, false);
                if (prep == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
                if (prep < 0 || !user_range_ok(a1, bytes)) return -RELIEFOS_EFAULT;
            }
            return task_groups_set_mapped(task, task->user_ns,
                (const uint32_t *)(uintptr_t)a1, (uint32_t)size);
        }
        uint32_t count = task->groups ? task->groups->ngroups : 0;
        if (size < 0) return -RELIEFOS_EINVAL;
        if (!size) return count;
        if ((uint32_t)size < count) return -RELIEFOS_EINVAL;
        if (count) {
            uint64_t bytes = (uint64_t)count * sizeof(uint32_t);
            int prep = swap_prepare_user_range(task, a1, bytes, true);
            if (prep == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
            if (prep < 0 || !user_range_writable(a1, bytes)) return -RELIEFOS_EFAULT;
        }
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t id = user_namespace_id_from_kernel_munged(task->user_ns, true,
                task->groups->gid[i].val);
            __builtin_memcpy((char *)(uintptr_t)a1 + (size_t)i * sizeof(id), &id, sizeof(id));
        }
        return count;
    }








    if (number == LINUX_SYS_UMASK) {
        struct task_struct *task = sched_current_task();
        uint32_t old;
        if (!task) return -RELIEFOS_EPERM;
        old = (*sched_task_umask(task)) & 0777u;
        (*sched_task_umask(task)) = (uint32_t)a0 & 0777u;
        return old;
    }

    if(number==LINUX_SYS_MOUNT || number==LINUX_SYS_UMOUNT2 ||
       number==__NR_open_tree || number==__NR_fspick || number==__NR_mount_setattr ||
       number==__NR_fsopen || number==__NR_fsconfig || number==__NR_fsmount || number==__NR_move_mount) {
        struct task_struct *task=sched_current_task();
        return syscall_mount_control(task_lookup_namespace(task),task,number,a0,a1,a2,a3,a4);
    }

    return -RELIEFOS_ENOSYS;
}
