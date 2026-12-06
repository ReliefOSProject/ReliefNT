/* SPDX-License-Identifier: Apache-2.0 */
/** @file
 * @brief Namespace creation and switching through the real scheduler and VFS.
 */
#define TASK8_CLONE_TID_TEST 1
#define RELIEFNT_TEST_HEAP_ALLOC_GATE namespace_heap_admit
#include "sysv_shm_test.c"

#include <reliefnt/nsfs.h>

static struct task_file handle_file, ordinary_file;

/** @brief Resolve the two modeled file descriptions through the fixture FD boundary. */
struct task_file *task_file_for_fd(struct task *task, int fd)
{
    assert(task == sched_current_task());
    return fd == 3 ? &handle_file : fd == 4 ? &ordinary_file : NULL;
}

/** @brief Model implicit stdio, file descriptors and a separate PTY endpoint. */
int task_fd_descriptor_flags(struct task *task, int fd)
{
    assert(task == sched_current_task());
    if (fd == 0) return 0;
    if (fd == 5) return RELIEFOS_FD_CLOEXEC;
    struct task_file *file = task_file_for_fd(task, fd);
    return file ? (int)file->fd_flags : -LINUX_EBADF;
}

static int mount_budget = -1;
static int user_namespace_budget = -1;
static int uts_namespace_budget = -1;
static int net_namespace_budget = -1;
static unsigned mount_allocations, charges;
static const struct task *unpublished_child;

/** @brief Fail the second snapshot attachment, after staging the first one. */
bool namespace_heap_admit(uint64_t size)
{
    if (size == sizeof(struct net_namespace) && net_namespace_budget >= 0) {
        assert(!scheduler_lock.state);
        return net_namespace_budget-- > 0;
    }
    if (size == sizeof(struct uts_namespace) && uts_namespace_budget >= 0) {
        assert(!scheduler_lock.state);
        return uts_namespace_budget-- > 0;
    }
    if (size == sizeof(struct user_namespace) && user_namespace_budget >= 0) {
        assert(!scheduler_lock.state);
        return user_namespace_budget-- > 0;
    }
    if (size != sizeof(struct vfs_mount) || mount_budget < 0) return true;
    assert(!scheduler_lock.state && unpublished_child && !unpublished_child->pid);
    ++mount_allocations;
    return mount_budget-- > 0;
}

/** @brief Count child publication charges without linking the cgroup backend. */
void cgroup2_fork_commit(struct task *child, const struct task *parent)
{
    assert(child && child->pid && parent == sched_current_task() && scheduler_lock.state);
    ++charges;
}

struct clone_operands {
    struct clone_args args;
    uint32_t parent_tid, child_tid;
};

/** @brief Call the legacy clone frontend or decode a real clone3 argument block. */
static int64_t clone_namespace(struct task *parent, struct clone_operands *user,
                               bool versioned, uint64_t flags)
{
    user->args = (struct clone_args){.flags = flags, .exit_signal = 17,
        .parent_tid = (uintptr_t)&user->parent_tid, .child_tid = (uintptr_t)&user->child_tid};
    return versioned ? syscall_clone3(&parent->frame, (uintptr_t)&user->args, sizeof(user->args))
        : syscall_clone_prepared(&parent->frame, flags | 17, 0,
                                 user->args.parent_tid, user->args.child_tid, 0);
}

/** @brief Check distinct mount identities without replaying the diagnostic names. */
static void assert_snapshot(const struct task *copy, const struct task *source)
{
    const struct task_fs_paths *paths = sched_task_paths(copy), *old = sched_task_paths(source);
    assert(paths->ns && paths->ns != old->ns && paths->ns->references == 1);
    assert(paths->root.mount == paths->ns->root && paths->root.mount != old->root.mount);
    assert(paths->root.dentry == old->root.dentry && paths->cwd.dentry == old->cwd.dentry);
    assert(paths->cwd.mount != old->cwd.mount && paths->cwd.mount->ns == paths->ns);
    assert(paths->cwd.mount->point.mount == paths->root.mount);
    assert(!strcmp(sched_task_root(copy), "/cached-root") &&
           !strcmp(sched_task_cwd(copy), "/cached-cwd") && *sched_task_umask(copy) == 0027);
}

/** @brief Reap the successful fixture child with no external resources. */
static void retire_child(struct task *child)
{
    sched_task_fs_release(child);
    address_space_destroy(sched_task_as(child));
    sched_task_vma_release(child);
    syscall_release_task_files(child);
    task_groups_release(child);
    pid_namespace_put(child->pid_ns);
    pid_namespace_put(child->pid_ns_for_children);
    kernel_free(child->exec_argv);
    kernel_free(child->exec_envp);
    kernel_free(child->exec_data);
    sched_task_identity_detach(child);
    user_namespace_put(child->user_ns);
    uts_namespace_put(child->uts_ns);
    net_namespace_put(child->net_ns);
    task_zero(child);
    child->state = TASK_EXITED;
    child->running_cpu = SCHED_CPU_NONE;
    child->flags = TASK_FLAG_RESOURCES_RELEASED;
    vfs_reclaim_mounts(16);
}

/** @brief Check unshare's capability, failure atomicity and implicit CLONE_FS. */
static void check_unshare(struct task *task, const struct task *unpublished)
{
    uint64_t capability = task->cap_effective;
    task->cap_effective = 0;
    assert(syscall_unshare(task, CLONE_NEWNS) == -LINUX_EPERM);
    task->cap_effective = capability;
    assert(syscall_unshare(task, CLONE_NEWNS | (1ULL << 40)) == -LINUX_EINVAL);
    /* Linux permits selecting a future PID namespace together with a mount
     * namespace. The caller remains in its current PID namespace. */
    assert(!syscall_unshare(task, CLONE_NEWNS | CLONE_NEWPID));
    assert(!task_promote_shared(task, CLONE_FS));
    struct task sibling = {.shared_fs = task->shared_fs};
    ++sibling.shared_fs->references;
    struct vfs_namespace *old = sched_task_namespace(task);
    struct vfs_path root = sched_task_paths(task)->root, cwd = sched_task_paths(task)->cwd;

    assert(!syscall_unshare(task, 0) && task->shared_fs == sibling.shared_fs);
    assert(!syscall_unshare(task, CLONE_FS) && !task->shared_fs && sched_task_namespace(task) == old);
    assert(vfs_path_equal(&task->fs_paths.root, &root) && vfs_path_equal(&task->fs_paths.cwd, &cwd));
    sched_task_fs_release(&sibling);
    assert(!task_promote_shared(task, CLONE_FS));
    sibling.shared_fs = task->shared_fs;
    ++sibling.shared_fs->references;

    uint64_t mount_id = next_mount_id;
    unsigned root_refs = root.mount->references, cwd_refs = cwd.mount->references;
    unpublished_child = unpublished;
    mount_budget = 1;
    mount_allocations = 0;
    assert(syscall_unshare(task, CLONE_NEWNS) == -LINUX_ENOMEM);
    mount_budget = -1;
    assert(mount_allocations == 2 && next_mount_id == mount_id);
    assert(task->shared_fs == sibling.shared_fs && task->shared_fs->references == 2);
    assert(old->references == 1 && root.mount->references == root_refs && cwd.mount->references == cwd_refs);
    assert(vfs_path_equal(&task->shared_fs->paths.root, &root) &&
           vfs_path_equal(&task->shared_fs->paths.cwd, &cwd));

    assert(!syscall_unshare(task, CLONE_NEWNS | CLONE_FS));
    assert(!task->shared_fs && sibling.shared_fs->references == 1);
    assert(sched_task_namespace(&sibling) == old && old->references == 1);
    assert(vfs_path_equal(&sibling.shared_fs->paths.root, &root) &&
           vfs_path_equal(&sibling.shared_fs->paths.cwd, &cwd));
    assert_snapshot(task, &sibling);
    sched_task_fs_release(&sibling);
}

/** @brief Check FD admission, graph ownership and atomic visible-root selection. */
static void check_setns(struct task *task)
{
    assert(syscall_setns(task, -1, 0) == -LINUX_EBADF);
    assert(syscall_setns(task, 0, 0) == -LINUX_EINVAL); /* implicit stdin */
    assert(syscall_setns(task, 5, 0) == -LINUX_EINVAL); /* PTY */
    ordinary_file.kind = TASK_FILE_KIND_PIDFD;
    assert(syscall_setns(task, 4, CLONE_NEWNS) == -LINUX_EINVAL);
    ordinary_file.kind = 0;

    struct vfs_namespace *old = sched_task_namespace(task), *target = NULL;
    struct vfs_path root = sched_task_paths(task)->root, cwd = sched_task_paths(task)->cwd;
    assert(!vfs_namespace_clone(old, NULL, NULL, &target));
    assert(!nsfs_create_path(target, &handle_file.path_ref));
    handle_file.node = *vfs_path_node(&handle_file.path_ref);
    handle_file.fd_flags = RELIEFOS_FD_CLOEXEC;
    assert(target->references == 2);
    vfs_namespace_put(target); /* The handle is now the graph's sole owner. */

    /* Matching metadata and diagnostic labels are not namespace authority. */
    ordinary_file.node = handle_file.node;
    strcpy(ordinary_file.path, "mnt:[fake]");
    ordinary_file.offset = 17;
    assert(!vfs_path_anonymous(old->root, &ordinary_file.node, &ordinary_file.path_ref));
    assert(syscall_setns(task, 4, CLONE_NEWNS) == -LINUX_EINVAL);
    handle_file.flags = TASK_FILE_FLAG_PATH;
    assert(syscall_setns(task, 3, CLONE_NEWNS) == -LINUX_EBADF);
    handle_file.flags = 0;
    assert(syscall_setns(task, 3, CLONE_NEWNS | CLONE_NEWNET) == -LINUX_EINVAL);

    const uint64_t admin = 1ULL << CAP_SYS_ADMIN, chroot = 1ULL << CAP_SYS_CHROOT;
    task->cap_permitted = admin | chroot;
    task->cap_effective = admin;
    assert(syscall_setns(task, 3, 0) == -LINUX_EPERM);
    task->cap_effective = chroot;
    assert(syscall_setns(task, 3, CLONE_NEWNS) == -LINUX_EPERM);
    task->cap_effective = admin | chroot;
    assert(!task_promote_shared(task, CLONE_FS));
    struct task sibling = {.tgid = task->tgid, .shared_fs = task->shared_fs};
    ++sibling.shared_fs->references;
    assert(syscall_setns(task, 3, CLONE_NEWNS) == -LINUX_EINVAL);
    assert(task->shared_fs == sibling.shared_fs && sibling.shared_fs->references == 2);
    assert(sched_task_namespace(task) == old && target->references == 1);
    assert(vfs_path_equal(&sched_task_paths(task)->root, &root));
    assert(vfs_path_equal(&sched_task_paths(task)->cwd, &cwd));
    assert(!strcmp(sched_task_root(task), "/cached-root"));
    assert(!strcmp(sched_task_cwd(task), "/cached-cwd"));
    sched_task_fs_release(&sibling); /* A sole remaining CLONE_FS owner may join. */

    struct vfs_path anchor = {0};
    struct vfs_mount *cover = NULL;
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_DIR, .first_cluster = 202};
    assert(!vfs_namespace_root(target, &anchor) && anchor.mount == target->root);
    assert(!vfs_mount_new(&fs_ops, NULL, NULL, &node, &cover));
    assert(!vfs_mount_attach(target, cover, &anchor));
    vfs_path_put(&anchor);
    vfs_mount_put(cover);
    assert(!syscall_setns(task, 3, CLONE_NEWNS));
    assert(sched_task_namespace(task) == target && target->references == 2);
    assert(sched_task_paths(task)->root.mount == cover);
    assert(vfs_path_equal(&sched_task_paths(task)->root, &sched_task_paths(task)->cwd));
    assert(!strcmp(sched_task_root(task), "/") && !strcmp(sched_task_cwd(task), "/"));
    assert(*sched_task_umask(task) == 0027 && handle_file.fd_flags == RELIEFOS_FD_CLOEXEC);
    assert(task_file_for_fd(task, 4) == &ordinary_file && ordinary_file.offset == 17);
    assert(!syscall_setns(task, 3, 0) && target->references == 2);
    vfs_path_put(&ordinary_file.path_ref);
    vfs_path_put(&handle_file.path_ref);
    assert(target->references == 1);
    puts("PASS mount namespace FD admission, covered root and lifetime");
}

/** @brief Publish one real proc-style namespace mapping or setgroups policy. */
static void write_user_control(struct task *writer, struct user_namespace *target,
                               enum user_namespace_file_kind kind, const char *value)
{
    struct user_namespace_file file;
    uint32_t written;
    assert(!user_namespace_file_open(target, writer, kind, true, &file));
    assert(!user_namespace_file_write(&file, writer, 0, value, strlen(value), &written));
    assert(written == strlen(value));
    user_namespace_file_close(&file);
}

/** @brief Check full local authority without changing stored global identities. */
static void assert_user_scope(const struct task *task, const struct user_namespace *parent)
{
    const uint64_t capabilities = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1;
    assert(task->user_ns && task->user_ns->parent == parent && task->user_ns->owner == 1000);
    assert(task->uid == 1000 && task->euid == 1000 && task->suid == 1000 && task->fsuid == 1000);
    assert(task->gid == 100 && task->egid == 100 && task->sgid == 100 && task->fsgid == 100);
    assert(task->cap_effective == capabilities && task->cap_permitted == capabilities);
    assert(task->cap_bset == capabilities && !task->cap_inheritable && !task->cap_ambient);
    assert(!task->securebits && !task_initial_capabilities(task));
    assert(task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN));
    assert(!task_ns_capable(task, NULL, CAP_SYS_ADMIN));
    assert(user_namespace_id_from_kernel_munged(task->user_ns, false, 1000) == 65534);
}

/** @brief Exercise clone, clone3 and unshare user scopes, admission and rollback. */
static void check_user_namespaces(struct task *parent, struct task *child,
                                  struct clone_operands *user)
{
    assert(!sched_clone_validate_flags(CLONE_NEWUSER, 0));
    parent->uid = parent->euid = parent->suid = parent->fsuid = 1000;
    parent->gid = parent->egid = parent->sgid = parent->fsgid = 100;
    parent->cap_effective = 0;
    parent->cap_permitted = parent->cap_inheritable = parent->cap_bset = parent->cap_ambient = 4;
    parent->securebits = 0xff;
    parent->pdeath_signal = 10;
    sched_task_mm(parent)->nondumpable = false;
    parent->groups = kernel_malloc(sizeof(*parent->groups) + sizeof(uint32_t));
    assert(parent->groups);
    *parent->groups = (struct task_groups){.references = 1, .count = 1};
    parent->groups->ids[0] = 200;
    struct vfs_namespace *mount_ns = sched_task_namespace(parent);
    struct vfs_path root = sched_task_paths(parent)->root, cwd = sched_task_paths(parent)->cwd;
    for (unsigned versioned = 0; versioned < 2; ++versioned) {
        assert(clone_namespace(parent, user, versioned, CLONE_NEWUSER | CLONE_FS) == -LINUX_EINVAL);
        assert(sched_clone_validate_flags(CLONE_NEWUSER | CLONE_THREAD | CLONE_SIGHAND | CLONE_VM, 0)
               == -LINUX_EINVAL);
        uint64_t created = proc_created;
        unsigned old_charges = charges, pages = live_pages();
        uint64_t flags = CLONE_NEWUSER | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
        user->parent_tid = user->child_tid = 0x44444444;
        user_namespace_budget = 0;
        assert(clone_namespace(parent, user, versioned, flags) == -LINUX_ENOMEM);
        user_namespace_budget = -1;
        assert(!child->pid && !child->user_ns && proc_created == created && charges == old_charges);
        assert(user->parent_tid == 0x44444444 && user->child_tid == 0x44444444);
        shm_physical_budget = 0;
        assert(clone_namespace(parent, user, versioned, flags) == -LINUX_ENOMEM);
        shm_physical_budget = -1;
        assert(!child->pid && !child->user_ns && proc_created == created && charges == old_charges);
        assert(user->parent_tid == 0x44444444 && user->child_tid == 0x44444444);
        assert(live_pages() == pages && parent->groups->references == 1);

        int64_t pid = clone_namespace(parent, user, versioned, flags);
        assert(pid > 0 && child->pid == (uint32_t)pid && user->parent_tid == (uint32_t)pid);
        assert_user_scope(child, NULL);
        assert(!parent->user_ns && !parent->cap_effective && parent->cap_bset == 4);
        assert(parent->securebits == 0xff && parent->pdeath_signal == 10);
        assert(!sched_task_mm(parent)->nondumpable && !sched_task_mm(child)->nondumpable);
        assert(!child->pdeath_signal && child->groups == parent->groups && parent->groups->references == 2);
        assert(sched_task_namespace(child) == mount_ns);
        assert(vfs_path_equal(&sched_task_paths(child)->root, &root));
        assert(vfs_path_equal(&sched_task_paths(child)->cwd, &cwd));
        write_user_control(parent, child->user_ns, USER_NAMESPACE_UID_MAP, "0 1000 1\n");
        write_user_control(parent, child->user_ns, USER_NAMESPACE_SETGROUPS, "deny\n");
        write_user_control(parent, child->user_ns, USER_NAMESPACE_GID_MAP, "0 100 1\n");
        assert(user_namespace_id_to_kernel(child->user_ns, false, 0) == 1000);
        assert(user_namespace_id_to_kernel(child->user_ns, true, 0) == 100);
        retire_child(child);
        assert(parent->groups->references == 1 && live_pages() == pages);

        uint64_t mount_id = next_mount_id;
        unpublished_child = child;
        mount_budget = 1;
        assert(clone_namespace(parent, user, versioned, flags | CLONE_NEWNS) == -LINUX_ENOMEM);
        mount_budget = -1;
        assert(!child->pid && !child->user_ns && next_mount_id == mount_id);
        assert(sched_task_namespace(parent) == mount_ns && parent->groups->references == 1);
        assert(clone_namespace(parent, user, versioned, flags | CLONE_NEWNS) > 0);
        assert_user_scope(child, NULL);
        assert(sched_task_namespace(child)->user_ns == child->user_ns);
        assert(child->user_ns->references == 2);
        assert(vfs_path_mount_locked(&sched_task_paths(child)->root));
        retire_child(child);
        assert(live_pages() == pages && parent->groups->references == 1);
    }

    /* NEWUSER implies FS separation, but a live thread still prevents unshare. */
    assert(!task_promote_shared(parent, CLONE_FS));
    child->pid = 900;
    child->tgid = parent->tgid;
    child->state = TASK_READY;
    assert(syscall_unshare(parent, CLONE_NEWUSER) == -LINUX_EINVAL);
    child->pid = child->tgid = 0;
    child->state = TASK_EXITED;
    struct task sibling = {.shared_fs = parent->shared_fs};
    ++sibling.shared_fs->references;
    user_namespace_budget = 0;
    assert(syscall_unshare(parent, CLONE_NEWUSER | CLONE_FS) == -LINUX_ENOMEM);
    user_namespace_budget = -1;
    assert(!parent->user_ns && parent->shared_fs == sibling.shared_fs);
    assert(parent->shared_fs->references == 2 && parent->securebits == 0xff);
    assert(parent->pdeath_signal == 10 && !sched_task_mm(parent)->nondumpable);
    assert(!syscall_unshare(parent, CLONE_NEWUSER));
    assert_user_scope(parent, NULL);
    assert(!parent->shared_fs && sibling.shared_fs->references == 1);
    assert(parent->pdeath_signal == 10 && !sched_task_mm(parent)->nondumpable);
    assert(sched_task_namespace(parent) == mount_ns && sched_task_namespace(&sibling) == mount_ns);
    assert(vfs_path_equal(&parent->fs_paths.root, &root) && vfs_path_equal(&parent->fs_paths.cwd, &cwd));
    struct user_namespace *scope = parent->user_ns;
    assert(syscall_unshare(parent, CLONE_NEWUSER) == -LINUX_EPERM);
    assert(parent->user_ns == scope && scope->references == 1);
    write_user_control(parent, scope, USER_NAMESPACE_UID_MAP, "0 1000 1\n");
    assert(syscall_unshare(parent, CLONE_NEWUSER) == -LINUX_EPERM);
    write_user_control(parent, scope, USER_NAMESPACE_SETGROUPS, "deny\n");
    write_user_control(parent, scope, USER_NAMESPACE_GID_MAP, "0 100 1\n");
    unpublished_child = child;
    mount_budget = 1;
    assert(syscall_unshare(parent, CLONE_NEWUSER | CLONE_NEWNS) == -LINUX_ENOMEM);
    mount_budget = -1;
    assert(parent->user_ns == scope && sched_task_namespace(parent) == mount_ns);
    assert(scope->references == 1);
    assert(!syscall_unshare(parent, CLONE_NEWUSER | CLONE_NEWNS | CLONE_THREAD));
    assert_user_scope(parent, scope);
    assert(scope->references == 1 && parent->user_ns->setgroups_denied);
    assert(sched_task_namespace(parent)->user_ns == parent->user_ns && parent->user_ns->references == 2);
    user_namespace_put(parent->user_ns);
    parent->user_ns = NULL;
    sched_task_fs_release(&sibling);
    task_groups_release(parent);
    puts("PASS user namespace clone/clone3/unshare, local capabilities and atomic rollback");
}

/** @brief Catch forged scope handles, unauthorized joins and credential reuse. */
static void check_user_setns(struct task *task, struct task *thread)
{
    struct vfs_path initial = {0};
    assert(!nsfs_create_user_path(NULL, &initial));
    vfs_path_get(&initial, &ordinary_file.path_ref);
    assert(syscall_setns(task, 4, CLONE_NEWUSER) == -LINUX_EINVAL);
    vfs_path_put(&ordinary_file.path_ref);

    task->cap_effective = 0;
    struct user_namespace *target = NULL;
    assert(!user_namespace_create(task, &target));
    assert(!nsfs_create_user_path(target, &handle_file.path_ref));
    user_namespace_put(target);
    assert(target->references == 1);
    assert(syscall_setns(task, 3, CLONE_NEWNS) == -LINUX_EINVAL);
    handle_file.flags = TASK_FILE_FLAG_PATH;
    assert(syscall_setns(task, 3, CLONE_NEWUSER) == -LINUX_EBADF);
    handle_file.flags = 0;

    ordinary_file.node = *vfs_path_node(&handle_file.path_ref);
    assert(!vfs_path_anonymous(sched_task_namespace(task)->root, &ordinary_file.node,
                              &ordinary_file.path_ref));
    assert(syscall_setns(task, 4, CLONE_NEWUSER) == -LINUX_EINVAL);
    vfs_path_put(&ordinary_file.path_ref);
    task->euid = 2000;
    assert(syscall_setns(task, 3, CLONE_NEWUSER) == -LINUX_EPERM);
    assert(!task->user_ns && target->references == 1);
    task->euid = 1000;

    thread->pid = 902;
    thread->tgid = task->tgid;
    thread->state = TASK_READY;
    assert(syscall_setns(task, 3, CLONE_NEWUSER) == -LINUX_EINVAL);
    thread->pid = thread->tgid = 0;
    thread->state = TASK_EXITED;
    assert(!task_promote_shared(task, CLONE_FS));
    struct task sibling = {.shared_fs = task->shared_fs};
    ++sibling.shared_fs->references;
    assert(syscall_setns(task, 3, CLONE_NEWUSER) == -LINUX_EINVAL);
    assert(!task->user_ns && task->shared_fs->references == 2 && target->references == 1);
    sched_task_fs_release(&sibling);

    struct vfs_namespace *mount = sched_task_namespace(task);
    struct vfs_path root = sched_task_paths(task)->root, cwd = sched_task_paths(task)->cwd;
    task->cap_permitted = task->cap_inheritable = task->cap_bset = task->cap_ambient = 4;
    task->securebits = 0xff;
    task->pdeath_signal = 10;
    task->no_new_privs = true;
    sched_task_mm(task)->nondumpable = false;
    assert(!syscall_setns(task, 3, 0)); /* The parent owner needs no effective cap. */
    assert(task->user_ns == target && target->references == 2);
    assert_user_scope(task, NULL);
    assert(task->no_new_privs && task->pdeath_signal == 10 && !sched_task_mm(task)->nondumpable);
    assert(sched_task_namespace(task) == mount && *sched_task_umask(task) == 0027);
    assert(vfs_path_equal(&sched_task_paths(task)->root, &root));
    assert(vfs_path_equal(&sched_task_paths(task)->cwd, &cwd));
    assert(syscall_setns(task, 3, 0) == -LINUX_EINVAL);
    vfs_path_get(&initial, &ordinary_file.path_ref);
    assert(syscall_setns(task, 4, CLONE_NEWUSER) == -LINUX_EPERM);
    assert(task->user_ns == target && target->references == 2);
    vfs_path_put(&ordinary_file.path_ref);

    struct task creator = {.user_ns = target, .euid = 2000};
    struct user_namespace *descendant = NULL;
    assert(!user_namespace_create(&creator, &descendant));
    assert(!nsfs_create_user_path(descendant, &ordinary_file.path_ref));
    user_namespace_put(descendant);
    task->cap_effective = 0;
    assert(syscall_setns(task, 4, CLONE_NEWUSER) == -LINUX_EPERM);
    assert(task->user_ns == target && target->references == 3);
    task->cap_effective = UINT64_C(1) << CAP_SYS_ADMIN;
    assert(!syscall_setns(task, 4, CLONE_NEWUSER));
    assert(task->user_ns == descendant && descendant->references == 2 && target->references == 2);
    assert(sched_task_mm(task)->nondumpable && !task->pdeath_signal && task->no_new_privs);
    assert(!task->securebits && !task->cap_inheritable && !task->cap_ambient);
    assert(task->cap_effective == (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1);
    assert(syscall_setns(task, 3, CLONE_NEWUSER) == -LINUX_EPERM);

    vfs_path_put(&ordinary_file.path_ref);
    vfs_path_put(&handle_file.path_ref);
    vfs_path_put(&initial);
    assert(descendant->references == 1 && target->references == 1);
    task->user_ns = NULL;
    user_namespace_put(descendant);
    puts("PASS user namespace setns ownership, scope reset, thread/FS rejection and handle lifetime");
}

/** @brief Require both local join capabilities and authority over the graph owner. */
static void check_mount_user_setns(struct task *task)
{
    struct user_namespace *owner = NULL;
    assert(!user_namespace_create(task, &owner));
    struct vfs_namespace *old = sched_task_namespace(task), *target = NULL;
    assert(!vfs_namespace_clone_owned(old, owner, NULL, NULL, &target));
    assert(!nsfs_create_path(old, &ordinary_file.path_ref));
    assert(!nsfs_create_path(target, &handle_file.path_ref));
    vfs_namespace_put(target);
    task->user_ns = owner;
    assert(owner->references == 2);
    assert(syscall_setns(task, 4, CLONE_NEWNS) == -LINUX_EPERM);
    const uint64_t admin = UINT64_C(1) << CAP_SYS_ADMIN, chroot = UINT64_C(1) << CAP_SYS_CHROOT;
    const uint64_t denied[] = {0, admin, chroot};
    for (unsigned i = 0; i < sizeof(denied) / sizeof(denied[0]); ++i) {
        task->cap_effective = denied[i];
        assert(syscall_setns(task, 3, CLONE_NEWNS) == -LINUX_EPERM);
        assert(sched_task_namespace(task) == old);
    }
    task->cap_effective = admin | chroot;
    assert(!syscall_setns(task, 3, CLONE_NEWNS));
    assert(sched_task_namespace(task) == target && target->user_ns == owner);
    assert(!syscall_unshare(task, CLONE_NEWNS));
    assert(sched_task_namespace(task) != target && sched_task_namespace(task)->user_ns == owner);
    vfs_path_put(&ordinary_file.path_ref);
    vfs_path_put(&handle_file.path_ref);
    assert(owner->references == 2);
    task->user_ns = NULL;
    user_namespace_put(owner);
    puts("PASS mount namespace user ownership, local unshare and scoped setns authority");
}

/** @brief Exercise UTS sharing, owned copies and every namespace preparation rollback. */
static void check_uts_creation(struct task *parent, struct task *child,
                                struct clone_operands *user)
{
    assert(!parent->uts_ns && !parent->user_ns);
    assert(!uts_namespace_create(NULL, NULL, &parent->uts_ns));
    assert(!linux_uts_set("parent", 6, 0) && !linux_uts_set("parent.domain", 13, 1));
    struct uts_namespace *source = parent->uts_ns;
    const uint64_t admin = UINT64_C(1) << CAP_SYS_ADMIN;
    for (unsigned versioned = 0; versioned < 2; ++versioned) {
        parent->cap_effective = 0;
        assert(clone_namespace(parent, user, versioned, CLONE_NEWUTS) == -LINUX_EPERM);
        parent->cap_effective = admin;
        assert(clone_namespace(parent, user, versioned, 0) > 0);
        assert(child->uts_ns == source && source->references == 2);
        assert(!linux_uts_set("shared", 6, 0) && !strcmp(child->uts_ns->hostname, "shared"));
        retire_child(child);
        assert(source->references == 1);

        uint64_t created = proc_created, mount_id = next_mount_id;
        unsigned old_charges = charges, pages = live_pages();
        const uint64_t flags = CLONE_NEWUTS | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
        user->parent_tid = user->child_tid = 0x44444444;
        uts_namespace_budget = 0;
        assert(clone_namespace(parent, user, versioned, flags) == -LINUX_ENOMEM);
        uts_namespace_budget = -1;
        unpublished_child = child;
        mount_budget = 1;
        assert(clone_namespace(parent, user, versioned, flags | CLONE_NEWNS) == -LINUX_ENOMEM);
        mount_budget = -1;
        shm_physical_budget = 0;
        assert(clone_namespace(parent, user, versioned, flags) == -LINUX_ENOMEM);
        shm_physical_budget = -1;
        assert(!child->pid && !child->uts_ns && !child->user_ns);
        assert(source->references == 1 && proc_created == created && charges == old_charges);
        assert(next_mount_id == mount_id && live_pages() == pages);
        assert(user->parent_tid == 0x44444444 && user->child_tid == 0x44444444);

        assert(clone_namespace(parent, user, versioned, CLONE_NEWUTS | CLONE_FS) > 0);
        assert(child->uts_ns != source && !child->uts_ns->user_ns && source->references == 1);
        assert(!strcmp(child->uts_ns->hostname, "shared") &&
               !strcmp(child->uts_ns->domainname, "parent.domain"));
        assert(child->shared_fs == parent->shared_fs);
        current_task[0] = child;
        current_pid[0] = child->pid;
        assert(!linux_uts_set("isolated", 8, 0));
        current_task[0] = parent;
        current_pid[0] = parent->pid;
        char hostname[65], domainname[65];
        linux_uts_names(hostname, domainname);
        assert(!strcmp(hostname, "shared") && !strcmp(domainname, "parent.domain"));
        retire_child(child);

        parent->cap_effective = 0;
        assert(clone_namespace(parent, user, versioned, CLONE_NEWUSER | CLONE_NEWUTS) > 0);
        assert(child->uts_ns->user_ns == child->user_ns && child->user_ns->references == 2);
        assert(task_ns_capable(child, child->uts_ns->user_ns, CAP_SYS_ADMIN));
        assert(!task_ns_capable(child, source->user_ns, CAP_SYS_ADMIN));
        retire_child(child);
        parent->cap_effective = admin;
    }

    assert(!task_promote_shared(parent, CLONE_FS));
    struct task sibling = {.shared_fs = parent->shared_fs};
    ++sibling.shared_fs->references;
    parent->cap_effective = 0;
    assert(syscall_unshare(parent, CLONE_NEWUTS) == -LINUX_EPERM);
    parent->cap_effective = admin;
    uts_namespace_budget = 0;
    assert(syscall_unshare(parent, CLONE_NEWUTS) == -LINUX_ENOMEM);
    uts_namespace_budget = -1;
    unpublished_child = child;
    mount_budget = 1;
    assert(syscall_unshare(parent, CLONE_NEWUTS | CLONE_NEWNS) == -LINUX_ENOMEM);
    mount_budget = -1;
    assert(parent->uts_ns == source && source->references == 1);
    assert(parent->shared_fs == sibling.shared_fs && parent->shared_fs->references == 2);
    assert(!syscall_unshare(parent, CLONE_NEWUTS));
    assert(parent->uts_ns != source && !strcmp(parent->uts_ns->hostname, "shared"));
    assert(parent->shared_fs == sibling.shared_fs && parent->shared_fs->references == 2);
    sched_task_fs_release(&sibling);
    puts("PASS UTS fork sharing, clone/clone3 ownership, unshare and atomic rollback");
}

/** @brief Check authenticated UTS handles, dual authority and retained shared FS state. */
static void check_uts_setns(struct task *task)
{
    struct user_namespace *owner = NULL;
    struct uts_namespace *target = NULL;
    assert(!user_namespace_create(task, &owner));
    assert(!uts_namespace_create(task->uts_ns, owner, &target));
    assert(!nsfs_create_uts_path(target, &handle_file.path_ref));
    assert(!nsfs_create_uts_path(NULL, &ordinary_file.path_ref));
    uts_namespace_put(target);
    assert(target->references == 1 && owner->references == 2);
    assert(syscall_setns(task, 3, CLONE_NEWNS) == -LINUX_EINVAL);
    handle_file.flags = TASK_FILE_FLAG_PATH;
    assert(syscall_setns(task, 3, CLONE_NEWUTS) == -LINUX_EBADF);
    handle_file.flags = 0;
    struct uts_namespace *old = task->uts_ns;
    task->cap_effective = 0;
    assert(syscall_setns(task, 3, CLONE_NEWUTS) == -LINUX_EPERM);
    assert(task->uts_ns == old && target->references == 1);
    task->cap_effective = UINT64_C(1) << CAP_SYS_ADMIN;
    assert(!task_promote_shared(task, CLONE_FS));
    struct task sibling = {.shared_fs = task->shared_fs};
    ++sibling.shared_fs->references;
    assert(!syscall_setns(task, 3, 0));
    assert(task->uts_ns == target && target->references == 2);
    assert(task->shared_fs == sibling.shared_fs && task->shared_fs->references == 2);
    assert(!syscall_setns(task, 3, CLONE_NEWUTS) && target->references == 2);
    task->user_ns = owner;
    assert(syscall_setns(task, 4, CLONE_NEWUTS) == -LINUX_EPERM);
    task->cap_effective = 0;
    assert(syscall_setns(task, 3, CLONE_NEWUTS) == -LINUX_EPERM);
    task->cap_effective = UINT64_C(1) << CAP_SYS_ADMIN;
    assert(!syscall_setns(task, 3, CLONE_NEWUTS));
    task->user_ns = NULL;
    user_namespace_put(owner);
    vfs_path_put(&handle_file.path_ref);
    while (vfs_reclaim_mounts(16)) {}
    assert(target->references == 1 && target->user_ns->references == 1);
    assert(!syscall_setns(task, 4, CLONE_NEWUTS) && !task->uts_ns);
    assert(task->shared_fs == sibling.shared_fs);
    vfs_path_put(&ordinary_file.path_ref);
    sched_task_fs_release(&sibling);
    puts("PASS UTS setns typed handles, local/owner authority, shared FS and held lifetime");
}

/** @brief Catch shared network creation, wrong owners and partial namespace publication. */
static void check_net_creation(struct task *parent, struct task *child,
                               struct clone_operands *user)
{
    struct net_namespace *source = parent->net_ns;
    const uint64_t admin = UINT64_C(1) << CAP_SYS_ADMIN;
    for (unsigned versioned = 0; versioned < 2; ++versioned) {
        parent->cap_effective = 0;
        assert(clone_namespace(parent, user, versioned, CLONE_NEWNET) == -LINUX_EPERM);
        parent->cap_effective = admin;
        assert(clone_namespace(parent, user, versioned, 0) > 0);
        assert(child->net_ns == source && source->references == 2);
        retire_child(child);
        assert(source->references == 1);

        uint64_t created = proc_created, mount_id = next_mount_id;
        unsigned old_charges = charges, pages = live_pages();
        uint64_t flags = CLONE_NEWNET | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
        user->parent_tid = user->child_tid = 0x44444444;
        net_namespace_budget = 0;
        assert(clone_namespace(parent, user, versioned, flags) == -LINUX_ENOMEM);
        net_namespace_budget = -1;
        unpublished_child = child;
        mount_budget = 1;
        assert(clone_namespace(parent, user, versioned, flags | CLONE_NEWNS) == -LINUX_ENOMEM);
        mount_budget = -1;
        shm_physical_budget = 0;
        assert(clone_namespace(parent, user, versioned, flags) == -LINUX_ENOMEM);
        shm_physical_budget = -1;
        assert(!child->pid && !child->net_ns && !child->user_ns);
        assert(source->references == 1 && proc_created == created && charges == old_charges);
        assert(next_mount_id == mount_id && live_pages() == pages);
        assert(user->parent_tid == 0x44444444 && user->child_tid == 0x44444444);

        assert(clone_namespace(parent, user, versioned, CLONE_NEWNET | CLONE_FS) > 0);
        assert(child->net_ns && child->net_ns != source && child->net_ns->references == 1);
        assert(!child->net_ns->user_ns && !child->net_ns->loopback.up);
        assert(!child->net_ns->interfaces && !child->net_ns->ipv4_routes);
        assert(child->shared_fs == parent->shared_fs);
        retire_child(child);
        parent->cap_effective = 0;
        assert(clone_namespace(parent, user, versioned, CLONE_NEWUSER | CLONE_NEWNET) > 0);
        assert(child->net_ns->user_ns == child->user_ns && child->user_ns->references == 2);
        assert(task_ns_capable(child, child->net_ns->user_ns, CAP_SYS_ADMIN));
        assert(!task_ns_capable(child, source->user_ns, CAP_SYS_ADMIN));
        retire_child(child);
        parent->cap_effective = admin;
    }

    assert(!task_promote_shared(parent, CLONE_FS));
    struct task sibling = {.shared_fs = parent->shared_fs};
    ++sibling.shared_fs->references;
    struct vfs_namespace *mount = sched_task_namespace(parent);
    struct uts_namespace *uts = parent->uts_ns;
    parent->cap_effective = 0;
    assert(syscall_unshare(parent, CLONE_NEWNET) == -LINUX_EPERM);
    parent->cap_effective = admin;
    net_namespace_budget = 0;
    assert(syscall_unshare(parent, CLONE_NEWNET) == -LINUX_ENOMEM);
    net_namespace_budget = 0;
    assert(syscall_unshare(parent, CLONE_NEWUSER | CLONE_NEWUTS | CLONE_NEWNET) == -LINUX_ENOMEM);
    net_namespace_budget = -1;
    unpublished_child = child;
    mount_budget = 1;
    assert(syscall_unshare(parent, CLONE_NEWNET | CLONE_NEWNS) == -LINUX_ENOMEM);
    mount_budget = -1;
    assert(parent->net_ns == source && source->references == 1 && !parent->user_ns);
    assert(parent->uts_ns == uts && sched_task_namespace(parent) == mount);
    assert(parent->shared_fs == sibling.shared_fs && parent->shared_fs->references == 2);
    net_namespace_get(source);
    assert(!syscall_unshare(parent, CLONE_NEWNET));
    assert(parent->net_ns != source && !parent->net_ns->user_ns);
    assert(parent->shared_fs == sibling.shared_fs && parent->shared_fs->references == 2);
    net_namespace_put(parent->net_ns);
    parent->net_ns = source;
    sched_task_fs_release(&sibling);
    net_namespace_get(source);
    parent->cap_effective = 0;
    assert(!syscall_unshare(parent, CLONE_NEWUSER | CLONE_NEWNET));
    assert(parent->net_ns != source && parent->net_ns->user_ns == parent->user_ns);
    assert(parent->user_ns->references == 2);
    assert(task_ns_capable(parent, parent->net_ns->user_ns, CAP_SYS_ADMIN));
    assert(!task_ns_capable(parent, source->user_ns, CAP_SYS_ADMIN));
    net_namespace_put(parent->net_ns);
    parent->net_ns = source;
    assert(parent->user_ns->references == 1);
    user_namespace_put(parent->user_ns);
    parent->user_ns = NULL;
    parent->cap_effective = admin;
    puts("PASS NEWNET clone/clone3 sharing, owned creation, unshare and atomic rollback");
}

/** @brief Exercise real network handles, dual authority and FD-held namespace lifetime. */
static void check_net_setns(struct task *task)
{
    struct net_namespace *source = net_namespace_get(task->net_ns), *target = NULL;
    struct user_namespace *owner = NULL;
    assert(!user_namespace_create(task, &owner));
    assert(!net_namespace_create(owner, &target));
    assert(!nsfs_create_net_path(target, &handle_file.path_ref));
    assert(!nsfs_create_net_path(NULL, &ordinary_file.path_ref));
    struct net_namespace *initial = (void *)1;
    assert(nsfs_path_net_namespace(&ordinary_file.path_ref, &initial) && !initial);
    struct net_namespace *borrowed = NULL;
    assert(nsfs_path_net_namespace(&handle_file.path_ref, &borrowed) && borrowed == target);
    assert(nsfs_path_type(&handle_file.path_ref) == CLONE_NEWNET);
    net_namespace_put(target);
    assert(target->references == 1 && owner->references == 2);
    assert(syscall_setns(task, 3, CLONE_NEWUTS) == -LINUX_EINVAL);
    handle_file.flags = TASK_FILE_FLAG_PATH;
    assert(syscall_setns(task, 3, CLONE_NEWNET) == -LINUX_EBADF);
    handle_file.flags = 0;
    task->cap_effective = 0;
    assert(syscall_setns(task, 3, CLONE_NEWNET) == -LINUX_EPERM);
    assert(task->net_ns == source && target->references == 1);
    task->cap_effective = UINT64_C(1) << CAP_SYS_ADMIN;
    assert(!task_promote_shared(task, CLONE_FS));
    struct task sibling = {.shared_fs = task->shared_fs};
    ++sibling.shared_fs->references;
    assert(!syscall_setns(task, 3, 0));
    assert(task->net_ns == target && target->references == 2);
    assert(task->shared_fs == sibling.shared_fs && task->shared_fs->references == 2);
    assert(!syscall_setns(task, 3, CLONE_NEWNET) && target->references == 2);
    assert(!syscall_setns(task, 4, CLONE_NEWNET) && !task->net_ns);
    assert(target->references == 1);
    struct vfs_path retained = {0};
    vfs_path_get(&handle_file.path_ref, &retained);
    vfs_path_put(&handle_file.path_ref);
    handle_file.path_ref = retained;
    assert(target->references == 1);
    assert(!syscall_setns(task, 3, CLONE_NEWNET) && target->references == 2);
    task->user_ns = owner;
    assert(syscall_setns(task, 4, CLONE_NEWNET) == -LINUX_EPERM);
    task->cap_effective = 0;
    assert(syscall_setns(task, 3, CLONE_NEWNET) == -LINUX_EPERM);
    task->cap_effective = UINT64_C(1) << CAP_SYS_ADMIN;
    assert(!syscall_setns(task, 3, CLONE_NEWNET));
    task->user_ns = NULL;
    user_namespace_put(owner);
    vfs_path_put(&handle_file.path_ref);
    while (vfs_reclaim_mounts(16)) {}
    assert(target->references == 1 && target->user_ns->references == 1);
    assert(!syscall_setns(task, 4, CLONE_NEWNET) && !task->net_ns);
    assert(task->shared_fs == sibling.shared_fs);
    vfs_path_put(&ordinary_file.path_ref);
    sched_task_fs_release(&sibling);
    task->net_ns = source;
    puts("PASS network setns authentic handles, local/owner authority and FD lifetime");
}

int main(void)
{
    struct sched_task_object parent_object = {0}, child_object = {0};
    struct task *parent = &parent_object.task, *child = &child_object.task;
    struct task *entries[] = {parent, child};
    task_zero(parent);
    task_zero(child);
    parent->pid = parent->tgid = 801;
    parent->kind = TASK_KIND_USER;
    parent->state = TASK_RUNNING;
    parent->running_cpu = 0;
    task_init_limits(parent);
    child->state = TASK_EXITED;
    child->running_cpu = SCHED_CPU_NONE;
    child->flags = TASK_FLAG_RESOURCES_RELEASED;
    tasks = entries;
    task_count = task_capacity = 2;
    current_pid[0] = parent->pid;
    current_task[0] = parent;
    empty_clone_boundary = true;
    nx_enabled = true;

    uint64_t irq;
    kernel_execution_lock_irqsave(&irq);
    assert(address_space_create(sched_task_as(parent)));
    uint64_t physical = mm_alloc_page();
    struct clone_operands *user = mm_phys_to_virt(physical);
    assert(user && address_space_map_user_page(sched_task_as(parent), (uintptr_t)user,
                                               physical, RELIEFNT_PAGE_WRITABLE));
    struct vfs_namespace ns = {0};
    struct vfs_mount *root, *volume;
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_DIR, .first_cluster = 1};
    assert(!vfs_mount_new(&fs_ops, NULL, NULL, &node, &root));
    assert(!vfs_namespace_init(&ns, root));
    vfs_mount_put(root);
    assert(!sched_task_fs_start(parent, &ns));
    struct vfs_path jail = {0}, point = {0};
    node.first_cluster = 2;
    assert(!vfs_bind_child(&parent->fs_paths.root, "jail", &node, &jail));
    node.first_cluster = 3;
    assert(!vfs_bind_child(&jail, "work", &node, &point));
    node.first_cluster = 4;
    assert(!vfs_mount_new(&fs_ops, NULL, NULL, &node, &volume));
    assert(!vfs_mount_attach(&ns, volume, &point));
    vfs_path_put(&point);
    vfs_path_put(&parent->fs_paths.root);
    parent->fs_paths.root = jail;
    vfs_path_put(&parent->fs_paths.cwd);
    vfs_path_get(&(struct vfs_path){volume, volume->root}, &parent->fs_paths.cwd);
    vfs_mount_put(volume);
    task_copy_cwd(parent, "/cached-cwd");
    task_copy_identity_text(parent->root_dir, sizeof(parent->root_dir), "/cached-root");
    parent->umask = 0027;

    /* Effective capability is required, even for UID 0 with permitted SYS_ADMIN. */
    uint64_t capability = 1ULL << CAP_SYS_ADMIN;
    parent->cap_permitted = capability;
    parent->cap_effective = capability;
    struct net_namespace *network = NULL;
    assert(!net_namespace_create(NULL, &network));
    parent->net_ns = network;
    for (unsigned versioned = 0; versioned < 2; ++versioned) {
        parent->cap_effective = 0;
        assert(clone_namespace(parent, user, versioned, CLONE_NEWNS) == -LINUX_EPERM);
        parent->cap_effective = capability;
        assert(clone_namespace(parent, user, versioned, CLONE_NEWNS | CLONE_FS) == -LINUX_EINVAL);
        assert(!sched_clone_validate_flags(CLONE_NEWNS | CLONE_THREAD | CLONE_SIGHAND | CLONE_VM, 0));

        uint64_t mount_id = next_mount_id, before = proc_created;
        unsigned pages_before = live_pages(), root_refs = root->references, refs = volume->references;
        unsigned pins = fs_backend_pins, old_charges = charges;
        user->parent_tid = user->child_tid = 0x44444444;
        unpublished_child = child;
        mount_budget = 1;
        mount_allocations = 0;
        uint64_t flags = CLONE_NEWNS | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
        assert(clone_namespace(parent, user, versioned, flags) == -LINUX_ENOMEM);
        mount_budget = -1;
        assert(mount_allocations == 2 && next_mount_id == mount_id);
        assert(!child->pid && child->state == TASK_EXITED && !child->identity_token);
        assert(network->references == 1);
        assert(proc_created == before && charges == old_charges);
        assert(user->parent_tid == 0x44444444 && user->child_tid == 0x44444444);
        assert(ns.references == 1 && root->references == root_refs && volume->references == refs);
        assert(fs_backend_pins == pins && live_pages() == pages_before);

        int64_t pid = clone_namespace(parent, user, versioned, flags);
        assert(pid > 0 && child->pid == (uint32_t)pid && child->state == TASK_READY);
        assert(user->parent_tid == (uint32_t)pid && user->child_tid == 0x44444444);
        uint64_t tid = address_space_user_page_phys(sched_task_as(child), (uintptr_t)&user->child_tid);
        assert(tid && tid != physical);
        assert(((struct clone_operands *)mm_phys_to_virt(tid))->child_tid == (uint32_t)pid);
        assert(proc_created == before + 1 && charges == old_charges + 1);
        assert_snapshot(child, parent);
        assert(child->net_ns == network && network->references == 2);
        retire_child(child);
        assert(network->references == 1);
        assert(ns.references == 1 && root->references == root_refs && volume->references == refs);
    }
    struct user_namespace *user_scope;
    assert(!user_namespace_create(parent, &user_scope));
    parent->user_ns = user_scope;
    for (unsigned versioned = 0; versioned < 2; ++versioned) {
        assert(clone_namespace(parent, user, versioned, CLONE_NEWNS) > 0);
        assert_snapshot(child, parent);
        assert(sched_task_namespace(child)->user_ns == user_scope && user_scope->references == 3);
        retire_child(child);
        assert(clone_namespace(parent, user, versioned, 0) > 0);
        assert(child->user_ns == user_scope && user_scope->references == 2);
        task_clear_identity(child);
        assert(child->user_ns == user_scope);
        assert(child->net_ns == network && network->references == 2);
        retire_child(child);
        assert(user_scope->references == 1);
    }
    parent->user_ns = NULL;
    user_namespace_put(user_scope);
    for (unsigned versioned = 0; versioned < 2; ++versioned)
        assert(clone_namespace(parent, user, versioned, CLONE_NEWUSER) == -LINUX_EPERM);
    assert(syscall_unshare(parent, CLONE_NEWUSER) == -LINUX_EPERM);
    check_unshare(parent, child);
    check_setns(parent);
    check_user_namespaces(parent, child, user);
    check_user_setns(parent, child);
    check_mount_user_setns(parent);
    check_uts_creation(parent, child, user);
    check_uts_setns(parent);
    check_net_creation(parent, child, user);
    check_net_setns(parent);
    assert(parent->net_ns == network && network->references == 1);
    parent->net_ns = NULL;
    net_namespace_put(network);
    pid_namespace_put(parent->pid_ns);
    pid_namespace_put(parent->pid_ns_for_children);
    parent->pid_ns = parent->pid_ns_for_children = NULL;
    sched_task_fs_release(parent);
    /* Retiring nsfs captures can enqueue their graphs and backing mounts. */
    while (vfs_reclaim_mounts(16)) {}
    assert(!vfs_namespace_destroy(&ns) && !fs_backend_pins);
    address_space_destroy(sched_task_as(parent));
    assert(!live_pages());
    assert(!writable_aliases);
    assert(!vfs_reclaim_pending());
    current_task[0] = NULL;
    current_pid[0] = 0;
    tasks = NULL;
    task_count = task_capacity = 0;
    kernel_execution_unlock_irqrestore(irq);
    puts("PASS mount namespace creation, exact root/cwd rebinding and late rollback");
    return 0;
}
