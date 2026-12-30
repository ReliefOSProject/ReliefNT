/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/anon_inodes.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/fs_context.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include "../kernel/syscall/internal.h"
#include "vfs/mount_internal.h"
#include "internal.h"

static ssize_t fscontext_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    struct fs_context *fc = file->private_data;
    int err = mutex_lock_interruptible(&fc->uapi_mutex);
    if (err) return err;
    struct fc_log *log = fc->log.log;
    if (log->tail == log->head) {
        mutex_unlock(&fc->uapi_mutex);
        return -ENODATA;
    }
    unsigned int i = log->tail++ & 7;
    char *line = log->buffer[i];
    bool allocated = log->need_free & (1U << i);
    log->buffer[i] = NULL;
    log->need_free &= ~(1U << i);
    mutex_unlock(&fc->uapi_mutex);
    size_t len = strlen(line);
    ssize_t ret = len > count ? -EMSGSIZE :
                  copy_to_user(buf, line, len) ? -EFAULT : (ssize_t)len;
    if (allocated) kfree(line);
    return ret;
}

static int fscontext_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct fs_context *fc = file->private_data;
    file->private_data = NULL;
    put_fs_context(fc);
    return 0;
}

const struct file_operations fscontext_fops = {
    .read = fscontext_read,
    .release = fscontext_release,
};

static int fscontext_create_fd(struct fs_context *fc, unsigned int flags)
{
    if (IS_ERR(fc)) return PTR_ERR(fc);
    fc->log.log = kzalloc(sizeof(*fc->log.log), GFP_KERNEL_ACCOUNT);
    if (!fc->log.log) {
        put_fs_context(fc);
        return -ENOMEM;
    }
    refcount_set(&fc->log.log->usage, 1);
    int fd = anon_inode_getfd("[fscontext]", &fscontext_fops, fc, O_RDWR | flags);
    if (fd < 0) put_fs_context(fc);
    return fd;
}

static int fsopen(struct task_struct *task, u64 name, unsigned int flags)
{
    if (flags & ~FSOPEN_CLOEXEC) return -EINVAL;
    struct task_user_text text = {0};
    int rc = task_lookup_user_text(task, name, VFS_NAME_MAX + 1, false, &text);
    if (rc) return rc;
    struct file_system_type *type = get_fs_type(text.text);
    kernel_free(text.allocation);
    if (!type) return -ENODEV;
    struct fs_context *fc = fs_context_for_mount(type, 0);
    put_filesystem(type);
    return fscontext_create_fd(fc, flags & FSOPEN_CLOEXEC ? O_CLOEXEC : 0);
}

static int fspick(struct mnt_namespace *ns, struct task_struct *task, int dfd, u64 path, unsigned int flags)
{
    if (flags & ~(FSPICK_CLOEXEC | FSPICK_SYMLINK_NOFOLLOW | FSPICK_NO_AUTOMOUNT |
                  FSPICK_EMPTY_PATH)) return -EINVAL;
    struct vfs_lookup_result result = {0};
    int err = resolve_user_object_at_flags(ns, task, dfd, path, flags & FSPICK_EMPTY_PATH,
                                           false, flags & FSPICK_SYMLINK_NOFOLLOW ? 0 :
                                           VFS_LOOKUP_FOLLOW, &result);
    if (err) return err;
    if (!vfs_path_is_mount_root(&result.path)) err = -EINVAL;
    else {
        struct fs_context *fc = fs_context_for_reconfigure(result.path.dentry, 0, 0);
        err = fscontext_create_fd(fc, flags & FSPICK_CLOEXEC ? O_CLOEXEC : 0);
    }
    vfs_path_put(&result.path);
    return err;
}

static int vfs_cmd_create(struct fs_context *fc, bool exclusive)
{
    if (fc->phase != FS_CONTEXT_CREATE_PARAMS) return -EBUSY;
    fc->phase = FS_CONTEXT_CREATING;
    fc->exclusive = exclusive;
    int rc = task_ns_capable(sched_current_task(), fc->user_ns, CAP_SYS_ADMIN) ?
        vfs_get_tree(fc) : -EPERM;
    if (!rc) fc->phase = FS_CONTEXT_AWAITING_MOUNT;
    else if (rc == KERNEL_SYSCALL_SWAP_CONTENDED) fc->phase = FS_CONTEXT_CREATE_PARAMS;
    else fc->phase = FS_CONTEXT_FAILED;
    return rc;
}

static int vfs_cmd_reconfigure(struct fs_context *fc)
{
    if (fc->phase != FS_CONTEXT_RECONF_PARAMS) return -EBUSY;
    fc->phase = FS_CONTEXT_RECONFIGURING;
    int rc = task_ns_capable(sched_current_task(), fc->user_ns, CAP_SYS_ADMIN) ?
        reconfigure_super(fc) : -EPERM;
    if (rc) fc->phase = FS_CONTEXT_FAILED;
    else vfs_clean_context(fc);
    return rc;
}

static int fsconfig(struct task_struct *task, int fd, unsigned int cmd, u64 key_addr,
                    u64 val_addr, int aux)
{
    if (fd < 0) return -EINVAL;
    struct fs_parameter param = {0};
    struct task_user_text key = {0}, text = {0};
    switch (cmd) {
    case FSCONFIG_SET_FLAG:
        if (!key_addr || val_addr || aux) return -EINVAL;
        param.type = fs_value_is_flag;
        break;
    case FSCONFIG_SET_STRING:
        if (!key_addr || !val_addr || aux) return -EINVAL;
        param.type = fs_value_is_string;
        break;
    case FSCONFIG_SET_BINARY:
        if (!key_addr || !val_addr || aux <= 0 || aux > 1024 * 1024) return -EINVAL;
        param.type = fs_value_is_blob;
        break;
    case FSCONFIG_SET_PATH:
    case FSCONFIG_SET_PATH_EMPTY:
        if (!key_addr || !val_addr || (aux < 0 && aux != LINUX_AT_FDCWD)) return -EINVAL;
        param.type = fs_value_is_filename;
        param.dirfd = aux;
        break;
    case FSCONFIG_SET_FD:
        if (!key_addr || val_addr || aux < 0) return -EINVAL;
        param.type = fs_value_is_file;
        break;
    case FSCONFIG_CMD_CREATE:
    case FSCONFIG_CMD_CREATE_EXCL:
    case FSCONFIG_CMD_RECONFIGURE:
        if (key_addr || val_addr || aux) return -EINVAL;
        break;
    default:
        return -EOPNOTSUPP;
    }

    struct fd desc = fdget(fd);
    if (fd_empty(desc)) return -EBADF;
    int rc = -EINVAL;
    if (fd_file(desc)->f_op != &fscontext_fops) goto out;
    struct fs_context *fc = fd_file(desc)->private_data;
    if (key_addr) {
        rc = task_lookup_user_text(task, key_addr, 256, false, &key);
        if (rc) goto out;
        param.key = key.text;
    }
    if (param.type == fs_value_is_string || param.type == fs_value_is_filename) {
        rc = task_lookup_user_text(task, val_addr, VFS_PATH_MAX,
                                   cmd != FSCONFIG_SET_PATH, &text);
        if (rc) goto out;
        param.size = strlen(text.text);
        if (param.type == fs_value_is_string) {
            param.string = kstrdup(text.text, GFP_KERNEL_ACCOUNT);
            if (!param.string) { rc = -ENOMEM; goto out; }
        } else {
            param.name = getname_kernel(text.text);
            if (IS_ERR(param.name)) {
                rc = PTR_ERR(param.name);
                param.name = NULL;
                goto out;
            }
        }
    } else if (param.type == fs_value_is_file) {
        param.file = fget(aux);
        if (!param.file) { rc = -EBADF; goto out; }
    } else if (param.type == fs_value_is_blob) {
        param.size = aux;
        param.blob = kzalloc(param.size + 1, GFP_KERNEL_ACCOUNT);
        if (!param.blob) { rc = -ENOMEM; goto out; }
        if (copy_from_user(param.blob, (void __user *)val_addr, param.size)) {
            rc = -EFAULT;
            goto out;
        }
    }
    rc = mutex_lock_interruptible(&fc->uapi_mutex);
    if (rc) goto out;
    rc = finish_clean_context(fc);
    if (rc) goto unlock;
    if (cmd == FSCONFIG_CMD_CREATE || cmd == FSCONFIG_CMD_CREATE_EXCL)
        rc = vfs_cmd_create(fc, cmd == FSCONFIG_CMD_CREATE_EXCL);
    else if (cmd == FSCONFIG_CMD_RECONFIGURE) rc = vfs_cmd_reconfigure(fc);
    else if (fc->phase != FS_CONTEXT_CREATE_PARAMS && fc->phase != FS_CONTEXT_RECONF_PARAMS)
        rc = -EBUSY;
    else {
        rc = vfs_parse_fs_param(fc, &param);
        if (rc == -EINVAL) errorfc(fc, "Invalid parameter '%s'", param.key);
    }
unlock:
    mutex_unlock(&fc->uapi_mutex);
out:
    if (param.type == fs_value_is_file) fput(param.file);
    else if (param.type == fs_value_is_filename) {
        if (param.name) putname(param.name);
    } else kfree(param.blob);
    kernel_free(key.allocation);
    kernel_free(text.allocation);
    fdput(desc);
    return rc;
}

static int fsmount(int fsfd, unsigned int flags, unsigned int attr)
{
    if (flags & ~FSMOUNT_CLOEXEC) return -EINVAL;
    int mnt_flags = mount_attr_flags(attr, true);
    if (mnt_flags < 0) return mnt_flags;

    struct fd desc = fdget(fsfd);
    if (fd_empty(desc)) return -EBADF;
    int rc = -EINVAL;
    if (fd_file(desc)->f_op != &fscontext_fops) goto out;
    struct fs_context *fc = fd_file(desc)->private_data;
    rc = mutex_lock_interruptible(&fc->uapi_mutex);
    if (rc) goto out;
    if (!fc->root) { rc = -EINVAL; goto unlock; }
    if (fc->phase != FS_CONTEXT_AWAITING_MOUNT) { rc = -EBUSY; goto unlock; }
    struct path root = fs_context_root(fc);
    struct file *file = open_detached_copy(&root, false);
    if (IS_ERR(file)) { rc = PTR_ERR(file); goto unlock; }
    struct vfsmount *mnt = file->f_path.mnt;
    mnt->mnt_flags = (mnt->mnt_flags & ~MNT_USER_SETTABLE_MASK) | mnt_flags;
    vfs_clean_context(fc);
    rc = get_unused_fd_flags(flags & FSMOUNT_CLOEXEC ? O_CLOEXEC : 0);
    if (rc >= 0) fd_install(rc, file);
    else fput(file);
unlock:
    mutex_unlock(&fc->uapi_mutex);
out:
    fdput(desc);
    return rc;
}
/** @brief Resolve and attach or move a held mount root.
 * @param ns Caller namespace. @param task Caller with retry-stable lookups.
 * @param from_fd Source directory descriptor. @param from Source user path.
 * @param to_fd Destination directory descriptor. @param to Destination user path.
 * @param flags Native move_mount flags. @return Zero or negative errno/retry.
 */
static int64_t mount_api_move(struct mnt_namespace *ns, struct task_struct *task, int32_t from_fd,
                              uint64_t from, int32_t to_fd, uint64_t to, uint32_t flags)
{
    const uint32_t supported = MOVE_MOUNT_F_SYMLINKS | MOVE_MOUNT_F_AUTOMOUNTS |
        MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_SYMLINKS | MOVE_MOUNT_T_AUTOMOUNTS |
        MOVE_MOUNT_T_EMPTY_PATH;
    if (flags & ~supported) return -EINVAL;
    struct vfs_lookup_result source = {0}, target = {0};
    int rc = resolve_user_object_at_flags(ns, task, from_fd, from,
        (flags & MOVE_MOUNT_F_EMPTY_PATH) != 0, false,
        flags & MOVE_MOUNT_F_SYMLINKS ? VFS_LOOKUP_FOLLOW : 0, &source);
    if (!rc) storage_release_task_io(task->pid);
    if (!rc) rc = resolve_user_object_at_flags(ns, task, to_fd, to,
        (flags & MOVE_MOUNT_T_EMPTY_PATH) != 0, false,
        flags & MOVE_MOUNT_T_SYMLINKS ? VFS_LOOKUP_FOLLOW : 0, &target);
    if (!rc) rc = vfs_mount_attach_path(ns, &source.path, &target.path);
    vfs_path_put(&source.path);
    vfs_path_put(&target.path);
    return rc;
}

/** @copydoc syscall_new_mount_control */
int64_t syscall_new_mount_control(struct mnt_namespace *ns, struct task_struct *task, uint64_t number,
                                  uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    switch (number) {
    case __NR_fsopen:
        return fsopen(task, a0, a1);
    case __NR_fsconfig:
        return fsconfig(task, a0, a1, a2, a3, a4);
    case __NR_fspick:
        return fspick(ns, task, a0, a1, a2);
    case __NR_fsmount:
        return fsmount(a0, a1, a2);
    case __NR_open_tree:
        return open_tree(ns, task, a0, a1, a2);
    case __NR_move_mount:
        if (task->landlock_domain) return -EPERM;
        return mount_api_move(ns, task, a0, a1, a2, a3, a4);
    case __NR_mount_setattr:
        return mount_setattr(ns, task, a0, a1, a2, a3, a4);
    default:
        return -ENOSYS;
    }
}
