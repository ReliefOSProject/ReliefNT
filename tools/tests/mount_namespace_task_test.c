/* SPDX-License-Identifier: Apache-2.0 */
/* Namespace syscalls against the production nsproxy, mount graph and nsfs. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/err.h>
#include <linux/fcntl.h>
#include <uapi/linux/fcntl.h>
#include <linux/file.h>
#include <linux/fdtable.h>
#include <linux/uaccess.h>
#include <reliefnt/memory_stats.h>
#include <linux/init.h>
#include <linux/cred.h>
#include <linux/nsproxy.h>
#include <linux/proc_ns.h>
#include <linux/sched.h>
#include <linux/tty.h>
#include <linux/user_namespace.h>
#include <linux/utsname.h>
#include <net/net_namespace.h>
#include <reliefnt/device_mapping.h>
#include <reliefnt/exec_file.h>
#include <reliefnt/sysv_shm.h>
#include <reliefnt/syscall_internal.h>
#include "../../fs/vfs/mount_internal.h"
#include "../../kernel/syscall/internal.h"
#include "../../kernel/sched/internal.h"

static struct sched_task_object parent_object, child_object;
#define actor (parent_object.task)
#define child (child_object.task)
static struct task_struct *task_entries[] = {&actor, &child};

static int mount_allocations_before_failure = -1;
static unsigned mount_attempts, provider_pins;
extern initcall_t nsfs_initcall[];


void *kernel_malloc(size_t bytes)
{
    if (bytes == sizeof(struct mount) && mount_allocations_before_failure >= 0) {
        ++mount_attempts;
        if (!mount_allocations_before_failure--) return NULL;
    }
    return calloc(1, bytes);
}

void kernel_free(void *memory) { free(memory); }

struct uts_namespace init_uts_ns = {
    .name = {.nodename = "original-host"},
    .ns = {.count = REFCOUNT_INIT(2), .ops = &utsns_operations, .inum = PROC_UTS_INIT_INO},
};

void task_sysv_sem_exit(struct task_struct *task) { assert(!task->sysv_undo); }
void task_sysv_msg_cancel(struct task_struct *task) { assert(!task->sysv_msg.queue); }
int task_sysv_sem_clone(struct task_struct *parent, struct task_struct *child_task, uint64_t flags)
{
    assert(parent == &actor && child_task == &child);
    assert(!parent->sysv_undo && !child_task->sysv_undo && !(flags & CLONE_SYSVSEM));
    return 0;
}

int sysv_shm_vma_clone(struct task_struct *task, struct task_vma *dst, const struct task_vma *src)
{
    assert(task == &child && !src->sysv_shm_attachment && !dst->sysv_shm_attachment);
    return 0;
}

void sysv_shm_vma_release(struct task_struct *task, struct task_vma *vma)
{
    assert(task == &child && !vma->sysv_shm_attachment);
}

uint64_t time_uptime_ms(void) { return 1; }

void cpu_accounting_retire_thread(struct task_struct *task)
{
    assert(task == &child && task->state == TASK_EXITED && task->running_cpu == SCHED_CPU_NONE);
}

void memory_snapshot_get(struct memory_snapshot *snapshot) { *snapshot = (struct memory_snapshot){0}; }

unsigned long copy_to_user(void *to, const void *from, unsigned long size)
{
    (void)to; (void)from; (void)size;
    abort();
}

uint32_t smp_cpu_count(void) { return 1; }
uint32_t smp_current_cpu(void) { return 0; }
bool smp_cpu_online(uint32_t cpu) { return cpu == 0; }
void smp_send_reschedule(uint32_t cpu) { (void)cpu; abort(); }

struct clone_operands {
    struct clone_args args;
    uint32_t parent_tid, child_tid;
};
static struct clone_operands parent_operands, child_operands;
static bool fail_mm_clone;
static unsigned children_published;

static bool user_operands_contain(uint64_t address, uint64_t size)
{
    uintptr_t start = (uintptr_t)&parent_operands;
    return address >= start && size <= sizeof(parent_operands) &&
           address - start <= sizeof(parent_operands) - size;
}

bool user_range_ok(uint64_t address, uint64_t size) { return user_operands_contain(address, size); }
bool user_range_writable(uint64_t address, uint64_t size)
{
    return user_operands_contain(address, size);
}

uint64_t address_space_user_page_phys(const struct mm_struct *mm, uint64_t address)
{
    assert(mm == sched_task_as(&actor) && user_operands_contain(address, 1));
    return mm->cr3;
}

void paging_writable_alias_add(struct paging_writable_alias *alias, uint64_t physical)
{
    assert(!alias->physical && physical == sched_task_as(&actor)->cr3);
    alias->physical = physical;
}

void paging_writable_alias_remove(struct paging_writable_alias *alias)
{
    assert(alias->physical == sched_task_as(&actor)->cr3);
    alias->physical = 0;
}

bool address_space_clone_cow(struct mm_struct *source, struct mm_struct *target)
{
    assert(source == sched_task_as(&actor) && target == sched_task_as(&child) && !target->cr3);
    if (fail_mm_clone) return false;
    target->cr3 = 0x2000;
    child_operands = parent_operands;
    return true;
}

void address_space_destroy(struct mm_struct *mm)
{
    assert(mm == sched_task_as(&child));
    mm->cr3 = 0;
    child_operands = (struct clone_operands){0};
}

bool address_space_user_page_writable(const struct mm_struct *mm, uint64_t address)
{
    assert(mm == sched_task_as(&child));
    return mm->cr3 && user_operands_contain(address, 1);
}

bool address_space_handle_cow_fault(struct mm_struct *mm, uint64_t address)
{
    (void)mm; (void)address;
    abort();
}

int user_copy_to_task(struct task_struct *task, uint64_t address, const void *from, uint64_t size)
{
    assert(task == &child && user_operands_contain(address, size));
    memcpy((char *)&child_operands + address - (uintptr_t)&parent_operands, from, size);
    return 0;
}

int mm_context_ensure_generation(struct mm_struct *mm, uint64_t *generation)
{
    assert(mm == sched_task_as(&child) && mm->cr3 && !raw_spin_is_locked(&scheduler_lock));
    *generation = 1;
    return 0;
}

void cgroup2_fork_commit(struct task_struct *task, const struct task_struct *parent)
{
    assert(task == &child && task->pid && parent == &actor && raw_spin_is_locked(&scheduler_lock));
    ++children_published;
}

void arch_fpu_save(void *state) { assert(state == sched_task_fpu_state(&child)); }


/* The model exposes neither poll waiters nor descriptor-specific state. */
void kernel_poll_readiness_notify(void) {}
void task_epoll_remove_file_description(struct task_file *file) { assert(!file->epoll_watches); }
void syscall_flock_release_owner(struct task_file *file) { assert(!file->flock_type); }
void syscall_record_locks_release(struct task_file *file) { assert(!file->record_lock_owner); }
void character_file_close(struct character_file *handle, struct task_file *file)
{
    assert(!handle && !file->character_file);
}
void storage_inode_write_put(struct storage_inode_ref *inode) { (void)inode; abort(); }
int storage_inode_put(struct storage_inode_ref *inode) { assert(!inode); return 0; }
void storage_inode_retain(struct storage_inode_ref *inode) { assert(!inode); }
int storage_inode_deny_write(struct storage_inode_ref *inode) { (void)inode; abort(); }
void storage_inode_allow_write(struct storage_inode_ref *inode) { (void)inode; abort(); }
void tty_kref_put(struct tty_struct *tty) { (void)tty; abort(); }
struct vfs_exec_source *vfs_exec_source_get(struct vfs_exec_source *source)
{ assert(!source); return NULL; }
void vfs_exec_source_put(struct vfs_exec_source *source) { assert(!source); }
int device_mapping_get(struct device_mapping *mapping) { (void)mapping; abort(); }
void device_mapping_put(struct device_mapping *mapping) { (void)mapping; abort(); }
void device_mapping_retire_begin(struct device_mapping *mapping) { (void)mapping; abort(); }
void device_mapping_retire_end(struct device_mapping *mapping) { (void)mapping; abort(); }
int device_mapping_retain_range(struct device_mapping *mapping, uint64_t offset, uint64_t length)
{ (void)mapping; (void)offset; (void)length; abort(); }
void device_mapping_release_range(struct device_mapping *mapping, uint64_t offset, uint64_t length,
                                  bool notify)
{ (void)mapping; (void)offset; (void)length; (void)notify; abort(); }
void device_vma_open(struct task_vma *vma) { (void)vma; abort(); }
void device_vma_close(struct task_vma *vma) { (void)vma; abort(); }
void task_pipe_release(struct task_file *file) { assert(!(file->flags & TASK_FILE_FLAG_PIPE)); }
void task_socket_release(struct task_file *file) { assert(!file->socket_ino); }
void task_inet_release(struct task_file *file) { assert(!file->socket_ino); }
void task_shm_release(struct task_file *file) { assert(!file->aux); }
void task_epoll_destroy(struct task_epoll *epoll) { (void)epoll; abort(); }
void task_regular_file_init(struct task_file *file) { assert(!file->filp.f_op); }

static int fs_lookup(void *context, const struct storage_node *parent,
                     const char *name, struct storage_node *out)
{
    (void)context; (void)parent; (void)name; (void)out;
    return -ENOENT;
}

static int fs_retain(void *context, const struct storage_node *node, void **pin)
{
    (void)context; (void)node;
    ++provider_pins;
    *pin = &provider_pins;
    return 0;
}

static void fs_release(void *context, const struct storage_node *node, void *pin)
{
    (void)context; (void)node;
    assert(pin == &provider_pins && provider_pins);
    --provider_pins;
}

static bool fs_same(void *context, const struct storage_node *a, const struct storage_node *b)
{
    (void)context;
    return a->first_cluster == b->first_cluster;
}

static const struct vfs_backend_ops fs_ops = {
    .lookup = fs_lookup, .retain = fs_retain, .release = fs_release, .same_node = fs_same,
};

static struct mount *new_mount(unsigned cluster)
{
    struct mount *mount;
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_DIR, .first_cluster = cluster};
    assert(!vfs_mount_new(&fs_ops, NULL, NULL, &node, &mount));
    return mount;
}

static void make_shared_fs(struct task_struct *sibling)
{
    struct task_fs_state *shared = kernel_malloc(sizeof(*shared));
    assert(shared && !actor.shared_fs && !sibling->shared_fs);
    shared->references = 2;
    shared->paths = actor.fs_paths;
    shared->umask = actor.umask;
    strcpy(shared->root_dir, actor.root_dir);
    strcpy(shared->cwd, actor.cwd);
    actor.fs_paths = (struct task_fs_paths){0};
    actor.shared_fs = sibling->shared_fs = shared;
}

static void assert_snapshot(const struct task_fs_paths *paths, const struct task_fs_paths *old)
{
    assert(paths->ns && paths->ns != old->ns);
    assert(paths->root.mnt == &paths->ns->root->mnt && paths->root.mnt != old->root.mnt);
    assert(paths->root.dentry == old->root.dentry && paths->cwd.dentry == old->cwd.dentry);
    struct mount *cwd = real_mount(paths->cwd.mnt);
    assert(paths->cwd.mnt != old->cwd.mnt && cwd->mnt_ns == paths->ns);
    assert(cwd->point.mnt == paths->root.mnt);
}

static int64_t clone_namespace(bool clone3, uint64_t flags)
{
    uintptr_t parent_tid = (uintptr_t)&parent_operands.parent_tid;
    uintptr_t child_tid = (uintptr_t)&parent_operands.child_tid;
    parent_operands.args = (struct clone_args){.flags = flags, .exit_signal = 17,
        .parent_tid = parent_tid, .child_tid = child_tid};
    return clone3 ? syscall_clone3(&actor.frame, (uintptr_t)&parent_operands.args,
                                   sizeof(parent_operands.args))
        : syscall_clone_prepared(&actor.frame, flags | 17, 0, parent_tid, child_tid, 0);
}

static void retire_child(void)
{
    sched_task_set_state_locked(&child, TASK_EXITED);
    sched_task_fs_release(&child);
    address_space_destroy(sched_task_as(&child));
    sched_task_vma_release(&child);
    put_files_struct(child.files);
    put_signal_struct(child.signal);
    task_groups_release(&child);
    pid_namespace_unassign_task_locked(&child);
    put_pid_ns(child.pid_ns);
    kernel_free(child.exec_argv);
    kernel_free(child.exec_envp);
    kernel_free(child.exec_data);
    sched_task_identity_detach(&child);
    put_user_ns(child.user_ns);
    exit_task_namespaces(&child);
    task_zero(&child);
    child.state = TASK_EXITED;
    child.running_cpu = SCHED_CPU_NONE;
    child.flags = TASK_FLAG_RESOURCES_RELEASED;
    while (vfs_reclaim_mounts(16)) {}
    net_namespace_reap();
}

static void check_clone(void)
{
    const uint64_t admin = UINT64_C(1) << CAP_SYS_ADMIN;
    const uint64_t flags = CLONE_NEWNS | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID;
    const uint32_t marker = 0x44444444;
    struct mnt_namespace *source = sched_task_namespace(&actor);
    const unsigned references = refcount_read(&source->ns.count);
    for (unsigned version = 0; version < 2; ++version) {
        actor.cap_effective = 0;
        assert(clone_namespace(version, CLONE_NEWNS) == -EPERM);
        actor.cap_effective = admin;
        assert(clone_namespace(version, CLONE_NEWNS | CLONE_FS) == -EINVAL);
        assert(clone_namespace(version, CLONE_NEWUSER) == -EPERM); /* chroot */

        uint64_t created = proc_created;
        unsigned publications = children_published;
        parent_operands.parent_tid = parent_operands.child_tid = marker;
        mount_allocations_before_failure = 1;
        mount_attempts = 0;
        assert(clone_namespace(version, flags) == -ENOMEM);
        mount_allocations_before_failure = -1;
        assert(mount_attempts == 2 && !child.pid);
        assert(refcount_read(&source->ns.count) == references);
        assert(parent_operands.parent_tid == marker && parent_operands.child_tid == marker);

        fail_mm_clone = true;
        assert(clone_namespace(version, flags) == -ENOMEM);
        fail_mm_clone = false;
        assert(!child.pid && !child.identity_token && child.state == TASK_EXITED);
        assert(proc_created == created && children_published == publications);
        assert(refcount_read(&source->ns.count) == references);
        assert(parent_operands.parent_tid == marker && parent_operands.child_tid == marker);

        int64_t pid = clone_namespace(version, flags);
        assert(pid > 0 && child.pid == (uint32_t)pid && child.state == TASK_READY);
        assert(parent_operands.parent_tid == (uint32_t)pid && parent_operands.child_tid == marker);
        assert(child_operands.child_tid == (uint32_t)pid);
        assert(proc_created == created + 1 && children_published == publications + 1);
        assert(child.nsproxy->mnt_ns == sched_task_namespace(&child));
        assert_snapshot(sched_task_paths(&child), sched_task_paths(&actor));
        assert(!strcmp(sched_task_root(&child), "/cached-root"));
        assert(!strcmp(sched_task_cwd(&child), "/cached-cwd") && *sched_task_umask(&child) == 0027);
        retire_child();
        assert(refcount_read(&source->ns.count) == references);
    }
    puts("PASS clone and clone3 mount namespaces, TID publication and early and late rollback");
}

static void check_unshare(void)
{
    const uint64_t capability = UINT64_C(1) << CAP_SYS_ADMIN;
    actor.cap_effective = 0;
    assert(syscall_unshare(&actor, CLONE_NEWNS) == -EPERM);
    actor.cap_effective = capability;
    assert(syscall_unshare(&actor, CLONE_NEWNS | (1ULL << 40)) == -EINVAL);
    assert(!syscall_unshare(&actor, CLONE_NEWNS | CLONE_NEWPID));
    assert(actor.nsproxy->pid_ns_for_children && !actor.pid_ns);

    struct task_struct sibling = {0};
    make_shared_fs(&sibling);
    struct nsproxy *proxy = actor.nsproxy;
    const struct task_fs_paths paths = *sched_task_paths(&actor);
    assert(!syscall_unshare(&actor, 0) && actor.shared_fs == sibling.shared_fs);
    assert(!syscall_unshare(&actor, CLONE_FS) && !actor.shared_fs && actor.nsproxy == proxy);
    assert(vfs_path_equal(&actor.fs_paths.root, &paths.root));
    assert(vfs_path_equal(&actor.fs_paths.cwd, &paths.cwd));
    sched_task_fs_release(&sibling);

    make_shared_fs(&sibling);
    unsigned references = refcount_read(&paths.ns->ns.count);
    unsigned pins = provider_pins;
    mount_allocations_before_failure = 1;
    mount_attempts = 0;
    assert(syscall_unshare(&actor, CLONE_NEWNS) == -ENOMEM);
    mount_allocations_before_failure = -1;
    assert(mount_attempts == 2 && actor.nsproxy == proxy);
    assert(actor.shared_fs == sibling.shared_fs && actor.shared_fs->references == 2);
    assert(refcount_read(&paths.ns->ns.count) == references && provider_pins == pins);
    assert(vfs_path_equal(&sched_task_paths(&actor)->root, &paths.root));
    assert(vfs_path_equal(&sched_task_paths(&actor)->cwd, &paths.cwd));

    assert(!syscall_unshare(&actor, CLONE_NEWNS | CLONE_FS));
    assert(!actor.shared_fs && sibling.shared_fs->references == 1);
    assert(actor.nsproxy->mnt_ns == sched_task_namespace(&actor));
    assert_snapshot(sched_task_paths(&actor), sched_task_paths(&sibling));
    assert(!strcmp(sched_task_root(&actor), "/cached-root"));
    assert(!strcmp(sched_task_cwd(&actor), "/cached-cwd") && *sched_task_umask(&actor) == 0027);
    sched_task_fs_release(&sibling);
    puts("PASS mount namespace unshare permissions, rollback, sharing and path identity");
}

static struct ns_common *held_namespace(void *data)
{
    struct ns_common *ns = data;
    refcount_inc(&ns->count);
    return ns;
}

static int capture(struct ns_common *ns, int flags)
{
    struct path path = {0};
    assert(!ns_get_path_cb(&path, held_namespace, ns));
    struct file *file = dentry_open(&path, flags, current_cred());
    path_put(&path);
    assert(!IS_ERR(file));
    assert(get_proc_ns(file_inode(file)) == ns);
    if (!(flags & O_PATH)) assert(proc_ns_file(file));
    int fd = get_unused_fd_flags(O_CLOEXEC);
    assert(fd >= 0);
    fd_install(fd, file);
    return fd;
}

static void release_handle(int fd)
{
    struct file *file = file_close_fd(fd);
    assert(file);
    fput(file);
    while (vfs_reclaim_mounts(16)) {}
}

static void check_secondary_namespaces(void)
{
    const uint64_t admin = UINT64_C(1) << CAP_SYS_ADMIN;
    const uint64_t all = (UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1;
    const uint64_t flags = CLONE_NEWUSER | CLONE_NEWUTS | CLONE_NEWNET;
    struct uts_namespace *original_uts = actor.nsproxy->uts_ns;
    struct mnt_namespace *mount = sched_task_namespace(&actor);
    unsigned mount_refs = refcount_read(&mount->ns.count);
    unsigned uts_refs = refcount_read(&original_uts->ns.count);
    unsigned published = children_published;

    for (unsigned clone3 = 0; clone3 < 2; ++clone3) {
        assert(clone_namespace(clone3, CLONE_NEWUTS) == -EPERM);
        assert(clone_namespace(clone3, CLONE_NEWNET) == -EPERM);
        assert(clone_namespace(clone3, CLONE_NEWUSER | CLONE_FS) == -EINVAL);
        fail_mm_clone = true;
        assert(clone_namespace(clone3, flags) == -ENOMEM);
        fail_mm_clone = false;
        net_namespace_reap();
        assert(!child.pid && !child.user_ns && children_published == published);
        assert(refcount_read(&mount->ns.count) == mount_refs);
        assert(refcount_read(&original_uts->ns.count) == uts_refs);

        assert(clone_namespace(clone3, flags) > 0);
        struct user_namespace *owner = child.user_ns;
        struct uts_namespace *uts = child.nsproxy->uts_ns;
        struct net *net = child.nsproxy->net_ns;
        assert(owner && !owner->parent && __kuid_val(owner->owner) == actor.euid);
        assert(child.cap_effective == all && child.cap_permitted == all && child.cap_bset == all);
        assert(!child.cap_ambient && !child.cap_inheritable && !child.securebits);
        assert(task_ns_capable(&child, owner, CAP_SYS_ADMIN));
        assert(!task_ns_capable(&child, NULL, CAP_SYS_ADMIN));
        assert(uts != original_uts && uts->user_ns == owner && net->user_ns == owner);
        assert(!strcmp(uts->name.nodename, original_uts->name.nodename));
        assert(net != &init_net && !net->interfaces && !net->ipv4_routes);
        assert(sched_task_namespace(&child) == mount);
        retire_child();
        assert(children_published == ++published && !actor.user_ns && !actor.nsproxy->net_ns);
        assert(refcount_read(&mount->ns.count) == mount_refs);
        assert(refcount_read(&original_uts->ns.count) == uts_refs);
    }

    actor.cap_effective = admin;
    int initial_uts = capture(&original_uts->ns, O_RDONLY);
    int initial_net = capture(&init_net.ns, O_RDONLY);
    assert(clone_namespace(false, CLONE_NEWUTS | CLONE_NEWNET) > 0);
    struct uts_namespace *uts = child.nsproxy->uts_ns;
    struct net *net = child.nsproxy->net_ns;
    int next_uts = capture(&uts->ns, O_RDONLY);
    int next_net = capture(&net->ns, O_RDONLY);
    retire_child();
    assert(refcount_read(&uts->ns.count) == 1 && refcount_read(&net->ns.count) == 1);

    actor.cap_effective = 0;
    assert(syscall_setns(&actor, next_uts, CLONE_NEWUTS) == -EPERM);
    assert(syscall_setns(&actor, next_net, CLONE_NEWNET) == -EPERM);
    assert(actor.nsproxy->uts_ns == original_uts && !actor.nsproxy->net_ns);

    struct task_struct sibling = {0};
    make_shared_fs(&sibling);
    actor.cap_effective = admin;
    assert(syscall_setns(&actor, next_net, CLONE_NEWUTS) == -EINVAL);
    assert(!syscall_setns(&actor, next_uts, CLONE_NEWUTS));
    assert(!syscall_setns(&actor, next_net, 0));
    assert(actor.nsproxy->uts_ns == uts && actor.nsproxy->net_ns == net);
    assert(refcount_read(&uts->ns.count) == 2 && refcount_read(&net->ns.count) == 2);
    assert(actor.shared_fs == sibling.shared_fs && actor.shared_fs->references == 2);
    assert(sched_task_namespace(&actor) == mount);
    assert(!syscall_setns(&actor, initial_uts, 0));
    assert(!syscall_setns(&actor, initial_net, CLONE_NEWNET));
    assert(actor.nsproxy->uts_ns == original_uts && !actor.nsproxy->net_ns);
    release_handle(next_net);
    release_handle(next_uts);
    release_handle(initial_net);
    release_handle(initial_uts);
    sched_task_fs_release(&sibling);
    sched_task_fs_unshare(&actor, NULL);
    actor.cap_effective = 0;
    net_namespace_reap();
    puts("PASS user, UTS and network namespace clone rollback, permissions and FD lifetime");
}

static void check_setns(void)
{
    assert(syscall_setns(&actor, -1, 0) == -EBADF);
    assert(syscall_setns(&actor, 0, 0) == -EBADF);
    struct mnt_namespace *old = sched_task_namespace(&actor), *target;
    const struct task_fs_paths paths = *sched_task_paths(&actor);
    assert(!vfs_namespace_clone(old, NULL, NULL, &target));
    int handle = capture(&target->ns, O_RDONLY);
    int path_only = capture(&target->ns, O_PATH);
    put_mnt_ns(target);
    assert(syscall_setns(&actor, path_only, CLONE_NEWNS) == -EBADF);
    release_handle(path_only);
    assert(syscall_setns(&actor, handle, CLONE_NEWUTS) == -EINVAL);

    /* An inode with matching metadata but a different provider is not nsfs. */
    struct path foreign = {0};
    struct task_file *namespace_file = task_file_for_fd(&actor, handle);
    assert(!vfs_path_anonymous(old->root, &namespace_file->node, &foreign));
    struct file *ordinary_file = dentry_open(&foreign, O_RDONLY, current_cred());
    vfs_path_put(&foreign);
    assert(!IS_ERR(ordinary_file));
    int ordinary = get_unused_fd_flags(0);
    assert(ordinary >= 0);
    fd_install(ordinary, ordinary_file);
    ordinary_file->f_pos = 17;
    assert(syscall_setns(&actor, ordinary, CLONE_NEWNS) == -EINVAL);

    const uint64_t admin = UINT64_C(1) << CAP_SYS_ADMIN;
    const uint64_t chroot = UINT64_C(1) << CAP_SYS_CHROOT;
    actor.cap_effective = admin;
    assert(syscall_setns(&actor, handle, 0) == -EPERM);
    actor.cap_effective = chroot;
    assert(syscall_setns(&actor, handle, CLONE_NEWNS) == -EPERM);
    actor.cap_effective = admin | chroot;
    struct task_struct sibling = {0};
    make_shared_fs(&sibling);
    assert(syscall_setns(&actor, handle, CLONE_NEWNS) == -EINVAL);
    assert(actor.shared_fs == sibling.shared_fs && actor.shared_fs->references == 2);
    assert(sched_task_namespace(&actor) == old && refcount_read(&target->ns.count) == 1);
    assert(vfs_path_equal(&sched_task_paths(&actor)->root, &paths.root));
    assert(vfs_path_equal(&sched_task_paths(&actor)->cwd, &paths.cwd));
    sched_task_fs_release(&sibling);

    struct path root = {0};
    assert(!vfs_namespace_root(target, &root) && root.mnt == &target->root->mnt);
    struct mount *cover = new_mount(202);
    assert(!vfs_mount_attach(target, cover, &root));
    vfs_path_put(&root);
    vfs_mount_put(cover);
    assert(!syscall_setns(&actor, handle, CLONE_NEWNS));
    assert(actor.nsproxy->mnt_ns == target && sched_task_namespace(&actor) == target);
    assert(refcount_read(&target->ns.count) == 3);
    assert(sched_task_paths(&actor)->root.mnt == &cover->mnt);
    assert(vfs_path_equal(&sched_task_paths(&actor)->root, &sched_task_paths(&actor)->cwd));
    assert(!strcmp(sched_task_root(&actor), "/") && !strcmp(sched_task_cwd(&actor), "/"));
    assert(*sched_task_umask(&actor) == 0027 && task_fd_descriptor_flags(&actor, handle) == LINUX_FD_CLOEXEC);
    assert(ordinary_file->f_pos == 17);
    assert(!syscall_setns(&actor, handle, 0) && refcount_read(&target->ns.count) == 3);
    release_handle(ordinary);
    release_handle(handle);
    assert(refcount_read(&target->ns.count) == 2);
    puts("PASS mount namespace FD admission, covered root and held lifetime");
}

int main(void)
{
    tasks = task_entries;
    task_count = task_capacity = 2;
    task_zero(&actor);
    task_zero(&child);
    actor.pid = actor.tgid = 801;
    actor.state = TASK_RUNNING;
    actor.kind = TASK_KIND_USER;
    actor.running_cpu = 0;
    actor.affinity_mask = 1;
    sched_task_as(&actor)->cr3 = 0x1000;
    current_task[0] = &actor;
    current_pid[0] = actor.pid;
    child.state = TASK_EXITED;
    child.running_cpu = SCHED_CPU_NONE;
    child.flags = TASK_FLAG_RESOURCES_RELEASED;
    actor.limits.nofile.rlim_cur = 64;
    actor.files = alloc_files();
    assert(actor.files);
    spin_lock_init(&actor.alloc_lock);
    actor.nsproxy = &init_nsproxy;
    get_nsproxy(actor.nsproxy);
    assert(!nsfs_initcall[0]());

    struct mnt_namespace ns = {0};
    struct mount *root = new_mount(1);
    assert(!vfs_namespace_init(&ns, root));
    vfs_mount_put(root);
    actor.nsproxy->mnt_ns = &ns;
    get_mnt_ns(&ns);
    assert(!sched_task_fs_start(&actor, &ns));
    check_secondary_namespaces();
    struct path jail = {0}, point = {0};
    const struct storage_node jail_node = {.type = RELIEFOS_FS_TYPE_DIR, .first_cluster = 2};
    const struct storage_node point_node = {.type = RELIEFOS_FS_TYPE_DIR, .first_cluster = 3};
    assert(!vfs_bind_child(&actor.fs_paths.root, "jail", &jail_node, &jail));
    assert(!vfs_bind_child(&jail, "work", &point_node, &point));
    struct mount *volume = new_mount(4);
    assert(!vfs_mount_attach(&ns, volume, &point));
    vfs_path_put(&point);
    vfs_path_put(&actor.fs_paths.root);
    actor.fs_paths.root = jail;
    vfs_path_put(&actor.fs_paths.cwd);
    vfs_path_get(&(struct path){&volume->mnt, volume->mnt.mnt_root}, &actor.fs_paths.cwd);
    vfs_mount_put(volume);
    strcpy(actor.cwd, "/cached-cwd");
    strcpy(actor.root_dir, "/cached-root");
    actor.umask = 0027;
    check_clone();
    check_unshare();
    check_setns();
    put_files_struct(actor.files);
    exit_task_namespaces(&actor);
    sched_task_fs_release(&actor);
    put_mnt_ns(init_nsproxy.mnt_ns);
    init_nsproxy.mnt_ns = NULL;
    while (vfs_reclaim_mounts(16)) {}
    assert(!vfs_namespace_destroy(&ns));
    assert(!provider_pins && !vfs_reclaim_pending());
    return 0;
}
