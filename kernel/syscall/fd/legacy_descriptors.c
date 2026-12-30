#include "../internal.h"
#include <linux/pidfd.h>
#include <reliefnt/fuse.h>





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
 * F_GETFL on a path-only descriptor translates the private kind to O_PATH.
 * Duplication and descriptor flag operations still work; status changes and
 * other commands requiring an open file description reject O_PATH with EBADF.
 */
int64_t syscall_legacy_descriptors(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;

    if (number == LINUX_SYS_PIPE) {
        return syscall_ipc_pipe(a0);
    }

    if (number == LINUX_SYS_PIPE2) {
        return syscall_ipc_pipe2(a0, a1);
    }

    if (number == LINUX_SYS_CLOSE) {
        struct task_struct *task = sched_current_task();
        /* Linux close takes unsigned int, including on native x86-64. */
        uint32_t fd = (uint32_t)a0;
        if (!task) return -RELIEFOS_EBADF;
#ifdef CONFIG_FUSE_FS
        if (!task->fuse_closing) {
            struct task_file *file = task_file_for_fd(task, (int)fd);
            if (file && file->provider_file && file->node.type==RELIEFOS_FS_TYPE_FILE &&
                (file->node.flags&STORAGE_NODE_FLAG_FUSE)) {
                task->fuse_closing=task_file_get(file);
                if (!task->fuse_closing) return -LINUX_ENOMEM;
                task->fuse_closing_fd=fd;
                (void)close_fd(fd);
            }
        }
        if (task->fuse_closing) {
            struct task_file *file=task->fuse_closing;
            int rc=fuse_file_flush(file,task->files->lock_owner);
            if (rc!=-LINUX_EAGAIN || !task->fuse_waiting) {
                task->fuse_closing=NULL;
                task_file_put(file);
            }
            return rc;
        }
#endif
        return close_fd(fd);
    }

    if (number == LINUX_SYS_DUP3) {
        struct task_struct *task = sched_current_task();
        int result;
        a2 = (uint32_t)a2;
        if ((int)a0 == (int)a1) return -RELIEFOS_EINVAL;
        if (a2 & ~(uint64_t)RELIEFOS_O_CLOEXEC) return -RELIEFOS_EINVAL;
        result = task_dup2_fd(task, (int)a0, (int)a1);
        if (result < 0) return result;
        if (a2 & RELIEFOS_O_CLOEXEC) set_close_on_exec(result, 1);
        return result;
    }

    if (number == LINUX_SYS_DUP || number == LINUX_SYS_DUP2 || number == LINUX_SYS_FCNTL) {
        struct task_struct *task = sched_current_task();
        /* fcntl's command is unsigned int; its argument remains unsigned long. */
        if (number == LINUX_SYS_FCNTL) a1 = (uint32_t)a1;
        if (number == LINUX_SYS_FCNTL &&
            ((a1 >= LINUX_F_GETLK && a1 <= LINUX_F_SETLKW) ||
             (a1 >= LINUX_F_OFD_GETLK && a1 <= LINUX_F_OFD_SETLKW)))
            return syscall_record_lock((int32_t)a0, (uint32_t)a1, a2);
        if (number == LINUX_SYS_DUP) return task_duplicate_file_fd(task, (int)a0, 0, 0);
        if (number == LINUX_SYS_DUP2) return task_dup2_fd(task, (int)a0, (int)a1);
        if (a1 == RELIEFOS_F_DUPFD || a1 == RELIEFOS_F_DUPFD_CLOEXEC)
            return task_duplicate_file_fd(task, (int)a0, (int)a2,
                a1 == RELIEFOS_F_DUPFD_CLOEXEC ? RELIEFOS_FD_CLOEXEC : 0);
        {
            struct task_file *file_fd = task_file_for_fd(task, (int)a0);
            /* Descriptor flags live in the descriptor table entry, never in
             * the shared open file description, and use the same storage as
             * ioctl(FIOCLEX/FIONCLEX) so the two interfaces cannot disagree.
             * Implicit stdin/stdout/stderr descriptors are covered as well. */
            if (a1 == RELIEFOS_F_GETFD) {
                return task_fd_descriptor_flags(task, (int)a0);
            }
            if (a1 == RELIEFOS_F_SETFD) {
                int ret = task_fd_set_descriptor_flags(task, (int)a0, (uint32_t)a2);
                return ret < 0 ? ret : 0;
            }
            if (file_fd && (file_fd->flags & TASK_FILE_FLAG_PATH)) {
                if (a1 == RELIEFOS_F_GETFL)
                    return task_file_status_flags(file_fd);
                return -RELIEFOS_EBADF;
            }
            if (!file_fd) return -RELIEFOS_EBADF;
            if (a1 == RELIEFOS_F_GETFL) return task_file_status_flags(file_fd);
            if (a1 == RELIEFOS_F_SETFL) {
                unsigned int mutable = RELIEFOS_O_APPEND | RELIEFOS_O_NONBLOCK;
                if (file_fd->flags & TASK_FILE_FLAG_PIPE) mutable |= LINUX_O_DIRECT;
                file_fd->flags = (file_fd->flags & ~mutable) | ((uint32_t)a2 & mutable);
                file_fd->filp.f_flags = task_file_status_flags(file_fd);
                return 0;
            }
            if (a1 == LINUX_F_GETPIPE_SZ || a1 == LINUX_F_SETPIPE_SZ)
                return task_pipe_capacity(file_fd, a1 == LINUX_F_SETPIPE_SZ, (uint32_t)a2);
            if (a1 == LINUX_F_GET_SEALS || a1 == LINUX_F_ADD_SEALS) {
                /* Linux memfd_fcntl: sealing is a shmem-file interface; pty
                 * and stream descriptors are not sealable and report EINVAL. */
                if (!file_fd) return -RELIEFOS_EINVAL;
                return a1 == LINUX_F_GET_SEALS
                    ? task_shm_get_seals(file_fd)
                    : task_shm_add_seals(file_fd, (uint32_t)a2);
            }
        }
        return -RELIEFOS_ENOSYS;
    }

    if (number == LINUX_SYS_FLOCK) {
        return syscall_flock(a0, (uint32_t)a1);
    }

    if (number == LINUX_SYS_CLOSE_RANGE) {
        struct task_struct *task = sched_current_task();
        uint32_t first = (uint32_t)a0;
        uint32_t last = (uint32_t)a1;
        uint32_t flags = (uint32_t)a2;
        if (!task) return -RELIEFOS_EPERM;
        if (last < first || (flags & ~6u)) return -RELIEFOS_EINVAL;
        bool resume=false;
#ifdef CONFIG_FUSE_FS
        resume=task->fuse_closing!=NULL;
        if (resume) first=task->fuse_closing_fd;
#endif
        if ((flags & 2u) && !resume) {
            int unshare_ret = syscall_unshare_task_files(task);
            if (unshare_ret < 0) return unshare_ret;
        }
        if (!task->files) return 0;
        unsigned int max = files_fdtable(task->files)->max_fds;
        for (unsigned int fd = first; fd < max && fd <= last; ++fd) {
            if (flags & 4u) set_close_on_exec(fd, 1);
            else {
                int64_t rc = syscall_dispatch_regs_legacy(LINUX_SYS_CLOSE, fd, 0, 0, 0, 0, 0);
#ifdef CONFIG_FUSE_FS
                if (rc == -LINUX_EAGAIN && task->fuse_closing) return rc;
#else
                (void)rc;
#endif
            }
        }
        return 0;
    }

    return -RELIEFOS_ENOSYS;
}
