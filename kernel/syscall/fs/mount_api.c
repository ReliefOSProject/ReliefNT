/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/cgroup.h>
#include <reliefnt/devfs.h>
#include <reliefnt/fat_options.h>
#include <reliefnt/fs_type.h>
#include <reliefnt/inventory.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/procfs.h>
#include <reliefnt/pstore.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/tmpfs.h>

enum syscall_fs_type {
    SYSCALL_FS_TMPFS,
    SYSCALL_FS_PROC,
    SYSCALL_FS_SYSFS,
    SYSCALL_FS_CGROUP2,
    SYSCALL_FS_PSTORE,
    SYSCALL_FS_BLOCK,
};

/* A context belongs to one open-file description, including its duplicates. */
struct syscall_fs_context {
    struct vfs_path root;
    struct user_namespace *user_ns;
    struct net_namespace *net_ns;
    struct pid_namespace *pid_ns;
    struct cgroup_namespace *cgroup_ns;
    struct fs_type_ref registered;
    char *source;
    uint32_t uid, gid, umask;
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
    pid_namespace_put(context->pid_ns);
    cgroup_namespace_put(context->cgroup_ns);
    fs_type_put(&context->registered);
    kernel_free(context->source);
    kernel_free(context);
}

/** @brief Create a supported filesystem configuration owned by a new descriptor.
 * @param task Calling descriptor-table owner. @param type_user User filesystem name.
 * @param flags Native fsopen flags. @return Descriptor or negative errno.
 * Captures tmpfs user ownership, proc PID view and sysfs network view at fsopen.
 * proc retains its PID namespace owner; block filesystems use the initial owner.
 * sysfs admission also checks its network owner. A block context pins its
 * registered provider until final close. Failure releases every reference.
 */
static int64_t mount_api_open(struct task *task, uint64_t type_user, uint32_t flags)
{
    if (flags & ~FSOPEN_CLOEXEC) return -RELIEFOS_EINVAL;
    struct task_user_text type = {0};
    int rc = task_lookup_user_text(task, type_user, VFS_NAME_MAX + 1, false, &type);
    if (rc) return rc;
    enum syscall_fs_type filesystem = SYSCALL_FS_TMPFS;
    struct fs_type_ref registered = {0};
    if (!__builtin_strcmp(type.text, "proc")) filesystem = SYSCALL_FS_PROC;
    else if (!__builtin_strcmp(type.text, "sysfs")) filesystem = SYSCALL_FS_SYSFS;
    else if (!__builtin_strcmp(type.text, "cgroup2")) filesystem = SYSCALL_FS_CGROUP2;
#ifdef CONFIG_PSTORE
    else if (!__builtin_strcmp(type.text, "pstore")) filesystem = SYSCALL_FS_PSTORE;
#endif
    else if (__builtin_strcmp(type.text, "tmpfs")) {
        filesystem = SYSCALL_FS_BLOCK;
        rc = fs_type_get(type.text, &registered);
        if (!rc && !(registered.type->flags & FS_REQUIRES_DEV)) rc = -RELIEFOS_ENODEV;
    }
    struct user_namespace *owner = NULL;
    if (filesystem == SYSCALL_FS_TMPFS) owner = task->user_ns;
    else if (filesystem == SYSCALL_FS_PROC) owner = task->pid_ns ? task->pid_ns->owner : NULL;
    else if (filesystem == SYSCALL_FS_CGROUP2) owner = cgroup_namespace_owner(task->cgroup_ns);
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
            .umask = *sched_task_umask(task),
            .type = filesystem, .user_ns = user_namespace_get(owner),
            .registered = registered,
            .pid_ns = filesystem == SYSCALL_FS_PROC ? pid_namespace_get(task->pid_ns) : NULL,
            .cgroup_ns = filesystem == SYSCALL_FS_CGROUP2 ?
                cgroup_namespace_get(task->cgroup_ns) : NULL,
            .net_ns = filesystem == SYSCALL_FS_SYSFS ? net_namespace_get(task->net_ns) : NULL};
        registered = (struct fs_type_ref){0};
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
    fs_type_put(&registered);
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
        else if (context->type == SYSCALL_FS_CGROUP2 &&
                 (!__builtin_strcmp(key.text, "nsdelegate") ||
                  !__builtin_strcmp(key.text, "memory_recursiveprot")))
            rc = cgroup2_validate_options(key.text);
        else rc = -RELIEFOS_EINVAL;
        if (rc || context->type != SYSCALL_FS_CGROUP2) goto done;
        if (!__builtin_strcmp(key.text, "ro") || !__builtin_strcmp(key.text, "rw")) goto done;
        size_t used = __builtin_strlen(context->options);
        size_t extra = __builtin_strlen(key.text);
        if (used + (used != 0) + extra + 1 > sizeof(context->options)) {
            rc = -RELIEFOS_EINVAL;
            goto done;
        }
        if (used) context->options[used++] = ',';
        __builtin_memcpy(context->options + used, key.text, extra + 1);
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
    if (context->type == SYSCALL_FS_SYSFS || context->type == SYSCALL_FS_CGROUP2 ||
        context->type == SYSCALL_FS_PSTORE) {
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
    const char *filesystem = context->type == SYSCALL_FS_BLOCK ? context->registered.type->name :
        context->type == SYSCALL_FS_PROC ? "proc" : "tmpfs";
    rc = syscall_mount_options(task, context->user_ns, filesystem, option, &mapped);
    const char *normalized = mapped ? mapped : option;
    if (!rc && context->type == SYSCALL_FS_BLOCK) {
        if (!__builtin_strcmp(filesystem, "vfat") || !__builtin_strcmp(filesystem, "exfat")) {
            struct fat_mount_options parsed = {0};
            rc = fat_options_parse(normalized, &parsed);
        } else if (__builtin_strcmp(filesystem, "ext3") || __builtin_strcmp(normalized, "data=ordered"))
            rc = -RELIEFOS_EINVAL;
    } else if (!rc) {
        rc = context->type == SYSCALL_FS_PROC ? proc_validate_mount_options(normalized) :
            tmpfs_validate_options(normalized);
    }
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

/** @brief Resolve a configured block source and invoke the pinned filesystem factory.
 * @param ns Caller graph under execution ownership and retry-stable lookup.
 * @param task Caller supplying current root, cwd and directory-search credentials.
 * @param context Block context with an owned provider reference and copied source.
 * @param flags Requested shared filesystem policy.
 * @param out Empty output receiving one detached mount on success.
 * @return Zero or negative source/type/provider/resource errno, including I/O retry.
 * The resolved source path pins its objects across the factory call. Every
 * failure leaves the context parameters available for another CREATE attempt.
 */
static int mount_api_block_tree(struct vfs_namespace *ns, struct task *task,
                                struct syscall_fs_context *context, uint64_t flags,
                                struct vfs_mount **out)
{
    if (!context->source || !context->source[0]) return -RELIEFOS_EINVAL;
    struct vfs_lookup_result found = {0};
    int rc = resolve_kernel_object_at_flags(ns, task, LINUX_AT_FDCWD, context->source,
        false, false, VFS_LOOKUP_FOLLOW, &found);
    if (!rc) {
        const struct storage_node *node = vfs_path_node(&found.path);
        struct storage_node device;
        if (node->flags & STORAGE_NODE_FLAG_RDEV) {
            struct linux_stat_abi status;
            rc = vfs_path_stat(&found.path, &status);
            if (!rc && (status.st_mode & LINUX_S_IFMT) != LINUX_S_IFBLK) rc = -LINUX_ENOTBLK;
            if (!rc) rc = devfs_lookup_rdev(LINUX_S_IFBLK, status.st_rdev, &device);
            if (!rc) node = &device;
        }
        if (!rc && !(node->flags & STORAGE_NODE_FLAG_DEV_BLOCK)) rc = -LINUX_ENOTBLK;
        if (!rc) {
            struct fs_mount_request request = {.source = context->source,
                .source_node = node, .options = context->options, .flags = flags,
                .uid = context->uid, .gid = context->gid, .umask = context->umask};
            rc = fs_type_get_tree(&context->registered, &request, out);
        }
    }
    vfs_path_put(&found.path);
    return rc;
}

/** @brief Create or reconfigure the context's filesystem transactionally.
 * @param ns Caller graph supplying retry-stable block-source lookup.
 * @param task Borrowed caller with stable user-namespace authority.
 * @param context Borrowed context. @param command CREATE or RECONFIGURE.
 * @return Zero or negative state, option, busy or resource errno.
 * CREATE requires context-owner ADMIN, RECONFIGURE checks the actual backend
 * owner. Pending parameters are consumed only after a successful operation.
 */
static int mount_api_commit(struct vfs_namespace *ns, struct task *task,
                            struct syscall_fs_context *context, uint32_t command)
{
    int rc;
    if (command == FSCONFIG_CMD_CREATE) {
        if (context->created) return -RELIEFOS_EBUSY;
        if (!task_ns_capable(task,context->user_ns,CAP_SYS_ADMIN)) return -RELIEFOS_EPERM;
        struct vfs_mount *mount = NULL;
        struct vfs_path root = {0};
        uint64_t flags = context->readonly_change > 0 ? MS_RDONLY : 0;
        if (context->type == SYSCALL_FS_PROC)
            rc = proc_create_vfs_mount_in_namespace(context->pid_ns,context->options,&mount);
        else if (context->type == SYSCALL_FS_SYSFS)
            rc = sysfs_create_vfs_mount_in_net(context->net_ns,&mount);
        else if (context->type == SYSCALL_FS_CGROUP2)
            rc = cgroup2_create_vfs_mount_in_namespace(context->cgroup_ns, context->source,
                                                       flags, context->options, &mount);
#ifdef CONFIG_PSTORE
        else if (context->type == SYSCALL_FS_PSTORE)
            rc = pstore_create_mount(context->source, flags, context->options, &mount);
#endif
        else if (context->type == SYSCALL_FS_BLOCK)
            rc = mount_api_block_tree(ns, task, context, flags, &mount);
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
 * @param ns Caller graph for resolving a registered block source at CREATE.
 * @param task Calling task. @param fd Context descriptor.
 * @param command Native fsconfig command. @param key User key or NULL.
 * @param value User value or NULL. @param aux Auxiliary argument, required zero.
 * @return Zero, negative errno or retry status, preserving state on failure.
 */
static int64_t mount_api_config(struct vfs_namespace *ns, struct task *task, int32_t fd, uint32_t command,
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
        return mount_api_commit(ns, task, context, command);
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
    if (number == __NR_fsconfig) return mount_api_config(ns, task, (int32_t)a0, (uint32_t)a1, a2, a3, (int32_t)a4);
    if (number == __NR_fsmount) return mount_api_mount(task, (int32_t)a0, (uint32_t)a1, (uint32_t)a2);
    if (number == __NR_move_mount && task && task->landlock_domain) return -RELIEFOS_EPERM;
    if (number == __NR_move_mount) return mount_api_move(ns, task, (int32_t)a0, a1, (int32_t)a2, a3, (uint32_t)a4);
    return -RELIEFOS_ENOSYS;
}
