#include "../internal.h"



/**
 * @brief Validate Linux open_how and apply its restrictions in the VFS walk.
 * @param dirfd Directory descriptor used for relative resolution.
 * @param pathname User pathname pointer.
 * @param how_ptr User open_how pointer.
 * @param size Size of the user open_how block.
 * @return New descriptor or negative errno.
 */
int64_t syscall_openat2(uint64_t dirfd, uint64_t pathname,
                               uint64_t how_ptr, uint64_t size)
{
    struct task_struct *task = sched_current_task();
    if (!task) return -LINUX_ESRCH;
    if (task->fifo_open_file)
        return syscall_open_object(task_lookup_namespace(task), task, (int32_t)dirfd, pathname, 0, 0);
    struct open_how how;
    const uint64_t supported_flags = LINUX_O_RDONLY | LINUX_O_WRONLY | LINUX_O_RDWR |
        LINUX_O_CREAT | LINUX_O_EXCL | LINUX_O_NOCTTY | LINUX_O_TRUNC |
        LINUX_O_APPEND | LINUX_O_NONBLOCK | LINUX_O_CLOEXEC | LINUX_O_DIRECTORY |
        LINUX_O_NOFOLLOW | LINUX_O_TMPFILE | LINUX_O_DSYNC | LINUX_O_SYNC |
        LINUX_O_LARGEFILE | LINUX_O_NOATIME | LINUX_O_PATH;
    const uint64_t valid_flags = supported_flags | LINUX_O_ASYNC | LINUX_O_DIRECT;
    const uint64_t valid_resolve = RESOLVE_NO_XDEV | RESOLVE_NO_MAGICLINKS |
        RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH | RESOLVE_IN_ROOT | RESOLVE_CACHED;
    if (size < sizeof(how)) return -RELIEFOS_EINVAL;
    if (size > 4096u) return -RELIEFOS_E2BIG;
    struct task_user_text snapshot;
    int error = task_lookup_user_bytes(task, how_ptr, (uint32_t)size, &snapshot);
    if (error) return error;
    for (uint64_t offset = sizeof(how); offset < size; ++offset) {
        if (snapshot.text[offset] != 0) {
            kernel_free(snapshot.allocation);
            return -RELIEFOS_E2BIG;
        }
    }
    __builtin_memcpy(&how, snapshot.text, sizeof(how));
    kernel_free(snapshot.allocation);
    /* Linux strips __FMODE_NONOTIFY before checking valid open flags. */
    how.flags &= ~0x04000000ULL;
    if (how.flags & ~valid_flags) return -RELIEFOS_EINVAL;
    if (how.resolve & ~valid_resolve) return -RELIEFOS_EINVAL;
    if ((how.resolve & (RESOLVE_BENEATH | RESOLVE_IN_ROOT)) ==
        (RESOLVE_BENEATH | RESOLVE_IN_ROOT)) return -RELIEFOS_EINVAL;
    bool tmpfile = (how.flags & (LINUX_O_TMPFILE & ~LINUX_O_DIRECTORY)) != 0;
    if (how.mode && !(how.flags & LINUX_O_CREAT) && !tmpfile) return -RELIEFOS_EINVAL;
    if (how.mode & ~07777ULL) return -RELIEFOS_EINVAL;
    if ((how.flags & (LINUX_O_CREAT | LINUX_O_DIRECTORY)) ==
        (LINUX_O_CREAT | LINUX_O_DIRECTORY)) return -RELIEFOS_EINVAL;
    if (tmpfile && (!(how.flags & LINUX_O_DIRECTORY) ||
                   !(how.flags & (LINUX_O_WRONLY | LINUX_O_RDWR)))) return -RELIEFOS_EINVAL;
    if ((how.flags & LINUX_O_PATH) && (how.flags &
        ~(uint64_t)(LINUX_O_PATH | LINUX_O_CLOEXEC | LINUX_O_DIRECTORY | LINUX_O_NOFOLLOW)))
        return -RELIEFOS_EINVAL;
    if (how.flags & ~supported_flags) return -RELIEFOS_EOPNOTSUPP;
    if ((how.resolve & RESOLVE_CACHED) && (tmpfile || (how.flags & (LINUX_O_CREAT | LINUX_O_TRUNC))))
        return KERNEL_SYSCALL_PATH_RETRY;
    unsigned lookup = 0;
    if (how.resolve & RESOLVE_NO_XDEV) lookup |= VFS_LOOKUP_NO_XDEV;
    if (how.resolve & RESOLVE_NO_MAGICLINKS) lookup |= VFS_LOOKUP_NO_MAGICLINKS;
    if (how.resolve & RESOLVE_NO_SYMLINKS) lookup |= VFS_LOOKUP_NO_SYMLINKS;
    if (how.resolve & RESOLVE_BENEATH) lookup |= VFS_LOOKUP_BENEATH;
    if (how.resolve & RESOLVE_IN_ROOT) lookup |= VFS_LOOKUP_IN_ROOT;
    if (how.resolve & RESOLVE_CACHED) lookup |= VFS_LOOKUP_CACHED;
    return syscall_open_object_resolve(task_lookup_namespace(task), task, (int32_t)dirfd,
                                       pathname, (uint32_t)how.flags, (uint32_t)how.mode, lookup);
}

/**
 * @brief Set held inode timestamps by pathname, empty-path or futimens FD.
 * @param task Borrowed caller whose fsuid/capabilities authorize the update.
 * @param dirfd Directory fd or the target fd when path_ptr is NULL.
 * @param path_ptr User pathname, or NULL for an fd-only operation.
 * @param times Validated access/modification times, with UTIME_NOW/UTIME_OMIT.
 * @param flags Lookup flags; fd-only operations require zero.
 * @param times_supplied Caller explicitly supplied the times vector.
 * @return Zero or negative errno. The common scope retains the exact operand
 * across metadata or provider waits. FUSE receives UTIME_NOW without sampling
 * the clock here so the daemon can enforce its own current-time permissions.
 * No diagnostic name replay or graph/module lock spans provider I/O. Each
 * filesystem applies its native range and granularity to the requested times.
 * CAP_FOWNER is checked in the initial user namespace.
 */
int64_t syscall_update_path_times(struct task_struct *task, int32_t dirfd, uint64_t path_ptr,
                                         const struct linux_timespec times[2], uint32_t flags,
                                         bool times_supplied)
{
    if (flags & ~(LINUX_AT_SYMLINK_NOFOLLOW | LINUX_AT_EMPTY_PATH))
        return -RELIEFOS_EINVAL;
    struct vfs_lookup_result found={0};
    int ret;
    if (!path_ptr && dirfd != LINUX_AT_FDCWD) {
        /* Linux do_utimes_fd: futimens uses a NULL pathname, not AT_EMPTY_PATH. */
        if (flags) return -RELIEFOS_EINVAL;
        struct task_file *file = task_file_for_io(task, dirfd);
        if (!file || (file->flags & TASK_FILE_FLAG_PATH)) return -RELIEFOS_EBADF;
        ret=resolve_kernel_object_at_flags(task_lookup_namespace(task), task,dirfd,"",true,false,0,&found);
    } else {
        ret=resolve_user_object_at_flags(task_lookup_namespace(task), task,dirfd,path_ptr,
            (flags&LINUX_AT_EMPTY_PATH)!=0,false,flags&LINUX_AT_SYMLINK_NOFOLLOW ? 0 : VFS_LOOKUP_FOLLOW,&found);
    }
    if (ret < 0) return ret;
    struct reliefos_permissions perms;
    ret = vfs_path_permissions(&found.path,&perms,false);
    bool both_now = times[0].tv_nsec == LINUX_UTIME_NOW && times[1].tv_nsec == LINUX_UTIME_NOW;
    if (!ret && task && task->fsuid != perms.uid && !(task_initial_capabilities(task)&(1ULL<<CAP_FOWNER))) {
        bool explicit_time = times_supplied && !both_now;
        ret=explicit_time ? -RELIEFOS_EPERM : fs_permissions_check_path(task,&found.path,FS_ACCESS_WRITE,false);
    }
    if (!ret) {
        struct linux_timespec now;
        const struct linux_timespec *atime = times[0].tv_nsec == LINUX_UTIME_OMIT ? NULL : &times[0];
        const struct linux_timespec *mtime = times[1].tv_nsec == LINUX_UTIME_OMIT ? NULL : &times[1];
        if (!(vfs_path_node(&found.path)->flags & STORAGE_NODE_FLAG_FUSE) &&
            (times[0].tv_nsec == LINUX_UTIME_NOW || times[1].tv_nsec == LINUX_UTIME_NOW)) {
            ret = time_clock_get(LINUX_CLOCK_REALTIME,&now);
            if (times[0].tv_nsec == LINUX_UTIME_NOW) atime = &now;
            if (times[1].tv_nsec == LINUX_UTIME_NOW) mtime = &now;
        }
        if (!ret) ret=vfs_path_utimens(&found.path,atime,mtime);
    }
    vfs_path_put(&found.path);return ret;
}
