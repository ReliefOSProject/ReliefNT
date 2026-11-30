/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/inventory.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/procfs.h>
#include <reliefnt/tmpfs.h>

enum syscall_fs_type {
    SYSCALL_FS_TMPFS,
    SYSCALL_FS_PROC,
    SYSCALL_FS_SYSFS,
};

/* A context belongs to one open-file description, including its duplicates. */
struct syscall_fs_context {
    struct vfs_path root;
    struct user_namespace *user_ns;
    struct net_namespace *net_ns;
    char *source;
    uint32_t uid, gid;
    enum syscall_fs_type type;
    bool created, mounted;
    int readonly_change;
    char options[VFS_PATH_MAX];
};

/** @copydoc syscall_fs_context_release */
void syscall_fs_context_release(void *object)
{
    struct syscall_fs_context *context = object;
    if (!context) return;
    vfs_path_put(&context->root);
    user_namespace_put(context->user_ns);
    net_namespace_put(context->net_ns);
    kernel_free(context->source);
    kernel_free(context);
}

/** @brief Create a supported filesystem configuration owned by a new descriptor.
 * @param task Calling descriptor-table owner. @param type_user User filesystem name.
 * @param flags Native fsopen flags. @return Descriptor or negative errno.
 * Captures tmpfs user ownership and sysfs network view and authority at fsopen.
 * proc keeps the initial PID-view owner. sysfs admission also checks its
 * network owner. Failure leaves no descriptor or namespace reference.
 */
static int64_t mount_api_open(struct task *task, uint64_t type_user, uint32_t flags)
{
    if (flags & ~FSOPEN_CLOEXEC) return -RELIEFOS_EINVAL;
    struct task_user_text type = {0};
    int rc = task_lookup_user_text(task, type_user, VFS_NAME_MAX + 1, false, &type);
    if (rc) return rc;
    enum syscall_fs_type filesystem = SYSCALL_FS_TMPFS;
    if (!__builtin_strcmp(type.text, "proc")) filesystem = SYSCALL_FS_PROC;
    else if (!__builtin_strcmp(type.text, "sysfs")) filesystem = SYSCALL_FS_SYSFS;
    else if (__builtin_strcmp(type.text, "tmpfs")) rc = -RELIEFOS_ENODEV;
    struct user_namespace *owner = NULL;
    if (filesystem == SYSCALL_FS_TMPFS) owner = task->user_ns;
    else if (filesystem == SYSCALL_FS_SYSFS) {
        owner = task->net_ns ? task->net_ns->user_ns : NULL;
        if (!rc && !task_ns_capable(task, owner, CAP_SYS_ADMIN)) rc = -RELIEFOS_EPERM;
    }
    struct syscall_fs_context *context = NULL;
    if (!rc) {
        context = kernel_malloc(sizeof(*context));
        if (!context) rc = -RELIEFOS_ENOMEM;
    }
    if (!rc) {
        *context = (struct syscall_fs_context){.uid = task->fsuid, .gid = task->fsgid,
            .type = filesystem, .user_ns = user_namespace_get(owner),
            .net_ns = filesystem == SYSCALL_FS_SYSFS ? net_namespace_get(task->net_ns) : NULL};
        struct task_file *file = NULL;
        int fd = task_allocate_fd(task, 0, &file);
        if (fd < 0) rc = fd;
        else {
            file->kind = TASK_FILE_KIND_FS_CONTEXT;
            file->node.type = RELIEFOS_FS_TYPE_DEVICE;
            file->fd_flags = flags & FSOPEN_CLOEXEC ? RELIEFOS_FD_CLOEXEC : 0;
            file->aux = (uint64_t)(uintptr_t)context;
            rc = fd;
        }
        if (rc < 0) syscall_fs_context_release(context);
    }
    kernel_free(type.allocation);
    return rc;
}

/** @brief Resolve the context pinned for an in-flight descriptor operation.
 * @param task Calling task. @param fd Native descriptor.
 * @param out Receives a borrowed context on success.
 * @return Zero, EBADF for a missing descriptor or EINVAL for another kind.
 */
static int mount_api_context(struct task *task, int32_t fd, struct syscall_fs_context **out)
{
    *out = NULL;
    struct task_file *file = task_file_for_io(task, fd);
    if (!file) return -RELIEFOS_EBADF;
    if (file->kind != TASK_FILE_KIND_FS_CONTEXT || !file->aux) return -RELIEFOS_EINVAL;
    *out = (struct syscall_fs_context *)(uintptr_t)file->aux;
    return 0;
}

/** @brief Validate and queue one supported parameter without partial state changes.
 * @param task Caller with an optional retry scope. @param context Live context.
 * @param command SET_FLAG or SET_STRING. @param key_user Required key.
 * @param value_user String value or NULL for a flag.
 * @return Zero or input, option, allocation or retry errno. Identity strings
 * use the writer's namespace once; the pending data stores global IDs.
 */
static int mount_api_parameter(struct task *task, struct syscall_fs_context *context,
                               uint32_t command, uint64_t key_user, uint64_t value_user)
{
    struct task_user_text key = {0}, value = {0};
    char *mapped = NULL;
    int rc = task_lookup_user_text(task, key_user, VFS_NAME_MAX + 1, false, &key);
    bool source = !rc && !__builtin_strcmp(key.text, "source");
    if (!rc && command == FSCONFIG_SET_STRING) {
        rc = task_lookup_user_text(task, value_user, source ? 256 : VFS_PATH_MAX, false, &value);
        if (source && rc == -RELIEFOS_ENAMETOOLONG) rc = -RELIEFOS_EINVAL;
    }
    if (rc) goto done;
    if (command == FSCONFIG_SET_FLAG) {
        if (context->type == SYSCALL_FS_PROC) rc = -RELIEFOS_EINVAL;
        else if (!__builtin_strcmp(key.text, "ro")) context->readonly_change = 1;
        else if (!__builtin_strcmp(key.text, "rw")) context->readonly_change = -1;
        else rc = -RELIEFOS_EINVAL;
        goto done;
    }
    if (source) {
        if (context->source) {
            rc = -RELIEFOS_EINVAL;
            goto done;
        }
        size_t length = __builtin_strlen(value.text) + 1;
        char *copy = kernel_malloc(length);
        if (!copy) {
            rc = -RELIEFOS_ENOMEM;
            goto done;
        }
        __builtin_memcpy(copy, value.text, length);
        context->source = copy;
        goto done;
    }
    if (context->type == SYSCALL_FS_SYSFS) {
        rc = -RELIEFOS_EINVAL;
        goto done;
    }

    size_t key_length = __builtin_strlen(key.text), value_length = __builtin_strlen(value.text);
    char option[128];
    if (!key_length || key_length + value_length + 2 > sizeof(option)) {
        rc = -RELIEFOS_EINVAL;
        goto done;
    }
    for (size_t i = 0; i < key_length; ++i) {
        if (key.text[i] == ',' || key.text[i] == '=') { rc = -RELIEFOS_EINVAL; goto done; }
    }
    for (size_t i = 0; i < value_length; ++i) {
        if (value.text[i] == ',') { rc = -RELIEFOS_EINVAL; goto done; }
    }
    __builtin_memcpy(option, key.text, key_length);
    option[key_length] = '=';
    __builtin_memcpy(option + key_length + 1, value.text, value_length + 1);
    rc = syscall_mount_options(task, context->user_ns,
        context->type == SYSCALL_FS_PROC ? "proc" : "tmpfs", option, &mapped);
    const char *normalized = mapped ? mapped : option;
    if (!rc) rc = context->type == SYSCALL_FS_PROC ? proc_validate_mount_options(normalized) :
        tmpfs_validate_options(normalized);
    if (rc) goto done;
    size_t used = __builtin_strlen(context->options);
    size_t extra = __builtin_strlen(normalized);
    if (used + (used != 0) + extra + 1 > sizeof(context->options)) {
        rc = -RELIEFOS_EINVAL;
        goto done;
    }
    if (used) context->options[used++] = ',';
    __builtin_memcpy(context->options + used, normalized, extra + 1);
done:
    kernel_free(mapped);
    kernel_free(key.allocation);
    kernel_free(value.allocation);
    return rc;
}

/** @brief Create or reconfigure the context's filesystem transactionally.
 * @param task Borrowed caller with stable user-namespace authority.
 * @param context Borrowed context. @param command CREATE or RECONFIGURE.
 * @return Zero or negative state, option, busy or resource errno.
 * CREATE requires context-owner ADMIN, RECONFIGURE checks the actual backend
 * owner. Pending parameters are consumed only after a successful operation.
 */
static int mount_api_commit(struct task *task,struct syscall_fs_context *context, uint32_t command)
{
    int rc;
    if (command == FSCONFIG_CMD_CREATE) {
        if (context->created) return -RELIEFOS_EBUSY;
        if (!task_ns_capable(task,context->user_ns,CAP_SYS_ADMIN)) return -RELIEFOS_EPERM;
        struct vfs_mount *mount = NULL;
        struct vfs_path root = {0};
        uint64_t flags = context->readonly_change > 0 ? MS_RDONLY : 0;
        if (context->type == SYSCALL_FS_PROC)
            rc = proc_create_vfs_mount_options(context->options,&mount);
        else if (context->type == SYSCALL_FS_SYSFS)
            rc = sysfs_create_vfs_mount_in_net(context->net_ns,&mount);
        else
            rc = storage_new_tmpfs_mount("none", flags, context->options,
                                         context->uid, context->gid, &mount);
        if (!rc) rc = vfs_mount_set_source(mount, context->source ? context->source : "none");
        if (!rc) rc = vfs_mount_set_user_namespace(mount, context->user_ns);
        if (!rc) rc = vfs_mount_detached_root(mount, &root);
        if (!rc && context->type == SYSCALL_FS_SYSFS && flags)
            rc = vfs_path_remount_options(&root, flags, "");
        vfs_mount_put(mount);
        if (!rc) {
            context->root = root;
            root = (struct vfs_path){0};
            context->created = true;
        }
        vfs_path_put(&root);
    } else {
        if (!context->mounted) return -RELIEFOS_EBUSY;
        if (!task_ns_capable(task,vfs_path_user_namespace(&context->root),CAP_SYS_ADMIN))
            return -RELIEFOS_EPERM;
        uint64_t flags = vfs_path_mount_flags(&context->root);
        if (context->readonly_change > 0) flags |= MS_RDONLY;
        else if (context->readonly_change < 0) flags &= ~MS_RDONLY;
        rc = vfs_path_remount_options(&context->root, flags, context->options);
    }
    if (!rc) {
        context->options[0] = 0;
        context->readonly_change = 0;
        if (command == FSCONFIG_CMD_RECONFIGURE) {
            kernel_free(context->source);
            context->source = NULL;
        }
    }
    return rc;
}

/** @brief Process one filesystem configuration request.
 * @param task Calling task. @param fd Context descriptor.
 * @param command Native fsconfig command. @param key User key or NULL.
 * @param value User value or NULL. @param aux Auxiliary argument, required zero.
 * @return Zero, negative errno or retry status, preserving state on failure.
 */
static int64_t mount_api_config(struct task *task, int32_t fd, uint32_t command,
                                uint64_t key, uint64_t value, int32_t aux)
{
    struct syscall_fs_context *context;
    int rc = mount_api_context(task, fd, &context);
    if (rc) return rc;
    if (aux) return -RELIEFOS_EINVAL;
    if (command == FSCONFIG_SET_FLAG || command == FSCONFIG_SET_STRING) {
        if (!key || (command == FSCONFIG_SET_FLAG && value) ||
            (command == FSCONFIG_SET_STRING && !value)) return -RELIEFOS_EINVAL;
        if (context->created && !context->mounted) return -RELIEFOS_EBUSY;
        return mount_api_parameter(task, context, command, key, value);
    }
    if (command == FSCONFIG_CMD_CREATE || command == FSCONFIG_CMD_RECONFIGURE) {
        if (key || value) return -RELIEFOS_EINVAL;
        return mount_api_commit(task,context, command);
    }
    return -RELIEFOS_EOPNOTSUPP;
}

/** @brief Materialize a configured filesystem as an O_PATH mount descriptor.
 * @param task Calling descriptor-table owner. @param fd Configuration descriptor.
 * @param flags Native fsmount flags. @param attributes Linux mount attributes.
 * @return Descriptor or negative errno. All failed publications retire the
 * clone and its path; the original context remains available for retry.
 */
static int64_t mount_api_mount(struct task *task, int32_t fd, uint32_t flags, uint32_t attributes)
{
    if (flags & ~FSMOUNT_CLOEXEC) return -RELIEFOS_EINVAL;
    const uint32_t supported = MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV |
        MOUNT_ATTR_NOEXEC | MOUNT_ATTR__ATIME | MOUNT_ATTR_NODIRATIME;
    if (attributes & ~supported) return -RELIEFOS_EINVAL;
    uint32_t atime = attributes & MOUNT_ATTR__ATIME;
    if (atime != 0 && atime != MOUNT_ATTR_NOATIME && atime != MOUNT_ATTR_STRICTATIME)
        return -RELIEFOS_EINVAL;
    struct syscall_fs_context *context;
    int rc = mount_api_context(task, fd, &context);
    if (rc) return rc;
    if (!context->created) return -RELIEFOS_EINVAL;
    if (context->mounted) return -RELIEFOS_EBUSY;
    uint64_t policy = 0;
    if (attributes & MOUNT_ATTR_RDONLY) policy |= MS_RDONLY;
    if (attributes & MOUNT_ATTR_NOSUID) policy |= MS_NOSUID;
    if (attributes & MOUNT_ATTR_NODEV) policy |= MS_NODEV;
    if (attributes & MOUNT_ATTR_NOEXEC) policy |= MS_NOEXEC;
    if (attributes & MOUNT_ATTR_NODIRATIME) policy |= MS_NODIRATIME;
    if (atime == MOUNT_ATTR_NOATIME) policy |= MS_NOATIME;
    else if (atime == MOUNT_ATTR_STRICTATIME) policy |= MS_STRICTATIME;
    else policy |= MS_RELATIME;
    struct vfs_mount *mount = NULL;
    struct vfs_path root = {0};
    rc = vfs_mount_clone_root(&context->root, &mount);
    if (!rc) rc = vfs_mount_set_flags(mount, policy);
    if (!rc) rc = vfs_mount_detached_root(mount, &root);
    if (!rc) {
        uint32_t open_flags = TASK_FILE_FLAG_PATH | (flags & FSMOUNT_CLOEXEC ? LINUX_O_CLOEXEC : 0);
        rc = alloc_task_fd(task, vfs_path_node(&root), open_flags, NULL);
        if (rc >= 0) {
            task_file_bind_path(task_file_for_fd(task, rc), &root);
            context->mounted = true;
            kernel_free(context->source);
            context->source = NULL;
        }
    }
    vfs_path_put(&root);
    vfs_mount_put(mount);
    return rc;
}

/** @brief Resolve and attach or move a held mount root.
 * @param ns Caller namespace. @param task Caller with retry-stable lookups.
 * @param from_fd Source directory descriptor. @param from Source user path.
 * @param to_fd Destination directory descriptor. @param to Destination user path.
 * @param flags Native move_mount flags. @return Zero or negative errno/retry.
 */
static int64_t mount_api_move(struct vfs_namespace *ns, struct task *task, int32_t from_fd,
                              uint64_t from, int32_t to_fd, uint64_t to, uint32_t flags)
{
    const uint32_t supported = MOVE_MOUNT_F_SYMLINKS | MOVE_MOUNT_F_AUTOMOUNTS |
        MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_SYMLINKS | MOVE_MOUNT_T_AUTOMOUNTS |
        MOVE_MOUNT_T_EMPTY_PATH;
    if (flags & ~supported) return -RELIEFOS_EINVAL;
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
int64_t syscall_new_mount_control(struct vfs_namespace *ns, struct task *task, uint64_t number,
                                  uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    if (number == __NR_fsopen) return mount_api_open(task, a0, (uint32_t)a1);
    if (number == __NR_fsconfig) return mount_api_config(task, (int32_t)a0, (uint32_t)a1, a2, a3, (int32_t)a4);
    if (number == __NR_fsmount) return mount_api_mount(task, (int32_t)a0, (uint32_t)a1, (uint32_t)a2);
    if (number == __NR_move_mount) return mount_api_move(ns, task, (int32_t)a0, a1, (int32_t)a2, a3, (uint32_t)a4);
    return -RELIEFOS_ENOSYS;
}
