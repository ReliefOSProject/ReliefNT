/* SPDX-License-Identifier: Apache-2.0 */
/* Real scheduler, hierarchy and cgroup backend. Model only MM/CPU, empty
 * descriptors, and the deferred notification boundary in this host fixture. */
#define RELIEFNT_FIXTURE_REAL_GROUPS
#define main exit_logging_fixture_main
#include "task_exit_logging_test.c"
#undef main
#include <reliefnt/deferred.h>
#include <reliefnt/fsnotify.h>
#include <reliefnt/text_stream.h>
#include <linux/poll.h>
#include <linux/proc_ns.h>
#include <linux/uaccess.h>
#include "../../fs/cgroup/internal.h"
#include "../../fs/mount.h"
#include <linux/mnt_namespace.h>
#include <linux/fdtable.h>

static bool fail_clone_setup;

/* The cgroup fixture uses kernel paths and has no userspace mount requests. */
unsigned long copy_from_user(void *to, const void *from, unsigned long size)
{
    (void)to;
    (void)from;
    (void)size;
    abort();
}

int resolve_user_object_at_flags(struct mnt_namespace *ns, struct task_struct *task,
                                 int32_t dirfd, uint64_t address, bool allow_empty,
                                 bool real_ids, uint32_t flags, struct vfs_lookup_result *out)
{
    (void)ns;
    (void)task;
    (void)dirfd;
    (void)address;
    (void)allow_empty;
    (void)real_ids;
    (void)flags;
    (void)out;
    abort();
}

bool proc_ns_file(const struct file *file)
{
    (void)file;
    abort();
}

/** @brief Supply physical memory for the scheduler's default process limits. */
uint64_t mm_total_memory_kib(void) { return 65536; }
uint64_t time_ticks(void) { return scheduler_ticks; }
/** @brief Give each modeled address space a nonzero root; no pages are accessed. */
bool address_space_create(struct mm_struct *as)
{ as->cr3 = 0x2000; return true; }
/** @brief Count fixture-owned mapped pages for memory.current assertions. */
uint64_t address_space_user_resident_kib(const struct mm_struct *as)
{ return as ? as->user_page_count * 4 : 0; }
/** @brief Accept only a stack on a created address space. */
bool address_space_map_user_stack(struct mm_struct *as, uint64_t top)
{ assert(as->cr3 && top); return true; }
/** @brief Model successful MM duplication; fork still runs its real scheduler path. */
bool address_space_clone_cow(struct mm_struct *from, struct mm_struct *to)
{ assert(from->cr3 && !to->cr3); return address_space_create(to); }
/** @brief Supply a generation without allocating a host page table. */
int mm_context_ensure_generation(struct mm_struct *as, uint64_t *generation)
{ assert(as->cr3 && !scheduler_lock_depth); *generation = 1; return 0; }
/** @brief The fixture never writes through a Linux clone TID pointer. */
bool user_range_writable(uint64_t address, uint64_t length)
{ (void)address; (void)length; abort(); }
/** @brief Reject unexpected user-memory writes. */
int user_copy_to_task(struct task_struct *task, uint64_t address, const void *source, uint64_t length)
{ (void)task; (void)address; (void)source; (void)length; abort(); }
/** @brief Reject unexpected page-permission queries. */
bool address_space_user_page_writable(const struct mm_struct *as, uint64_t address)
{ (void)as; (void)address; abort(); }
/** @brief Reject unexpected COW faults. */
bool address_space_handle_cow_fault(struct mm_struct *as, uint64_t address)
{ (void)as; (void)address; abort(); }
/** @brief No host FPU state is needed for scheduler accounting. */
void arch_fpu_task_init(void *state) { assert(state); }
/** @brief No host FPU state is needed when cloning an abstract task. */
void arch_fpu_save(void *state) { assert(state); }
/** @brief Only empty descriptor tables are modeled. */
int syscall_clone_task_files(const struct task_struct *parent, struct task_struct *child)
{ assert(parent->files && !parent->files->next_fd && child->files && !child->files->next_fd); return 0; }
/** @brief Inject a failure after fork has reserved its slot and cloned descriptors. */
int task_sysv_sem_clone(struct task_struct *parent, struct task_struct *child, uint64_t flags)
{ assert(!parent->sysv_undo && !child->sysv_undo && flags == 17); return fail_clone_setup ? -ENOMEM : 0; }
/** @brief No executable inode is installed in the modeled MM. */
void storage_inode_retain(struct storage_inode_ref *inode) { assert(!inode); }
/** @brief Reject an executable write denial on an empty image. */
int storage_inode_deny_write(struct storage_inode_ref *inode) { assert(!inode); abort(); }
/** @brief No mapped file descriptors are owned by the modeled MM. */
struct task_file *task_file_get(struct task_file *file) { assert(!file); return NULL; }
/** @brief Reject a device-backed VMA in the empty modeled address space. */
int device_mapping_get(struct device_mapping *mapping) { (void)mapping; abort(); }
/** @brief Reject a device-backed range in the empty modeled address space. */
int device_mapping_retain_range(struct device_mapping *mapping, uint64_t offset, uint64_t length)
{ (void)mapping; (void)offset; (void)length; abort(); }
/** @brief The modeled address space has no SysV shared-memory attachments. */
int sysv_shm_vma_clone(struct task_struct *task, struct task_vma *dst, const struct task_vma *src)
{ assert(task && dst && src && !src->sysv_shm_attachment); return 0; }
/** @brief Scheduling work may wake tasks and must not hold the scheduler lock. */
void kernel_deferred_request(enum kernel_deferred_service service)
{ assert(service == DEFERRED_VFS && !scheduler_lock_depth); }
/** @brief No inotify watchers; delivery itself must still run outside the lock. */
void fsnotify_emit(const struct fsnotify_key *key, uint32_t mask, uint32_t cookie,
                   const char *name, bool unlinked)
{ assert(key && mask == IN_MODIFY && !cookie && !name && !unlinked && !scheduler_lock_depth); }
/** @brief The fixtures for inotify itself live in the mount backend suite. */
bool fsnotify_has_watches(void) { return false; }
/** @brief Reject an unexpected watch deletion. */
void fsnotify_delete(const struct fsnotify_key *key) { (void)key; abort(); }

/** @brief Create and pin a child through the mounted cgroup backend. */
static struct path make_group(const struct path *parent, const char *name)
{
    const struct reliefos_permissions mode = {.mode = 0755};
    struct path path;
    assert(!vfs_path_create_node(parent, name, S_IFDIR, &mode, NULL, &path));
    return path;
}

/** @brief Remove an empty group through the mounted cgroup backend. */
static void remove_group(const struct path *path)
{
    struct mount *mount = real_mount(path->mnt);
    assert(!mount->ops->remove_node(mount->context, path, true));
}

/** @brief Read or write a cgroup control and check the exact returned bytes. */
static void control(const struct path *group, const char *name, const char *text, bool write)
{
    struct path path;
    char bytes[128];
    uint32_t count = 0;
    assert(!vfs_path_lookup_child(group, name, &path));
    struct mount *mount = real_mount(path.mnt);
    struct storage_node node = *vfs_path_node(&path);
    if (write)
        assert(!mount->ops->write(mount->context, &node, 0, text, strlen(text), &count));
    else
        assert(!mount->ops->read(mount->context, &node, 0, bytes, sizeof(bytes), &count, 0));
    if (count != strlen(text) || (!write && memcmp(bytes, text, count))) {
        fprintf(stderr, "cgroup control %s returned %u bytes '%.*s', expected '%s'\n",
                name, count, (int)count, bytes, text);
        abort();
    }
    vfs_path_put(&path);
}

/** @brief Check the real membership emitter, including its deleted-path suffix. */
static void membership(const struct task_struct *task, const char *expected)
{
    char bytes[80];
    struct text_stream text = {.buffer = bytes, .capacity = sizeof(bytes)};
    cgroup2_proc_emit(task, &text);
    assert(text.written == strlen(expected) && !memcmp(bytes, expected, text.written));
}

/** @brief Check exact hierarchical CPU microseconds through the real VFS reader. */
static void cpu_stat(const struct path *group, uint64_t user, uint64_t system)
{
    char expected[128];
    snprintf(expected, sizeof(expected), "usage_usec %llu\nuser_usec %llu\nsystem_usec %llu\n",
             (unsigned long long)(user + system), (unsigned long long)user,
             (unsigned long long)system);
    struct path path;
    char bytes[256];
    uint32_t count = 0;
    assert(!vfs_path_lookup_child(group, "cpu.stat", &path));
    struct mount *mount = real_mount(path.mnt);
    assert(!mount->ops->read(mount->context, vfs_path_node(&path), 0,
                                  bytes, sizeof(bytes), &count, 0));
    assert(count >= strlen(expected) && !memcmp(bytes, expected, strlen(expected)));
    vfs_path_put(&path);
}

/** @brief Exercise SMP settlement, migration, exit tails and retained ancestor history. */
static void check_cpu_accounting(const struct path *root, struct task_struct *actor)
{
    fixture_online_cpus = 2;
    struct path parent = make_group(root, "cpu-jobs");
    struct path left = make_group(&parent, "left");
    struct path right = make_group(&parent, "right");
    cpu_stat(root, 0, 0);
    cpu_stat(&left, 0, 0);
    control(&parent, "cgroup.controllers", "pids\n", false);
    control(&parent, "cgroup.subtree_control", "+pids", true);
    control(&left, "cgroup.procs", "0", true);
    int64_t pid = sched_create_user_task("cpu-worker", RELIEFNT_USER_BASE, USER_STACK_TOP,
                                        actor->pid, 0);
    assert(pid > 0 && !sched_publish_user_task((uint32_t)pid));
    struct task_struct *child = sched_find((uint32_t)pid);
    assert(child && !(child->flags & TASK_FLAG_WAITABLE_CHILD));
    char number[16];
    snprintf(number, sizeof(number), "%u", child->pid);
    control(&right, "cgroup.procs", number, true);

    sched_set_running(actor->pid);
    sched_account_mode(false);
    fixture_current_cpu = 1;
    sched_set_running(child->pid);
    sched_account_mode(false);
    fixture_current_cpu = 0;
    assert(actor->running_cpu == 0 && child->running_cpu == 1);
    scheduler_ticks += 2;
    cpu_stat(&left, 20000, 0);
    cpu_stat(&right, 20000, 0);
    cpu_stat(&parent, 40000, 0);
    cpu_stat(root, 40000, 0);
    cpu_stat(root, 40000, 0);

    sched_account_mode(true);
    scheduler_ticks += 3;
    control(&left, "cgroup.procs", number, true);
    cpu_stat(&left, 20000, 30000);
    cpu_stat(&right, 50000, 0);
    scheduler_ticks += 4;
    cpu_stat(&left, 60000, 70000);
    cpu_stat(&parent, 110000, 70000);
    sched_account_mode(false);
    sched_task_set_state_locked(actor, TASK_READY);
    child->state = TASK_BLOCKED;
    scheduler_ticks += 1;
    cpu_stat(&left, 80000, 70000);
    actor->state = TASK_RUNNING;
    control(&right, "cgroup.procs", "0", true);

    sched_exit(child->pid, 0);
    assert(child->cgroup && child->running_cpu == 1);
    control(&left, "cgroup.events", "populated 0\nfrozen 0\n", false);
    control(&parent, "pids.current", "2\n", false);
    remove_group(&left);
    scheduler_ticks += 2;
    cpu_stat(&parent, 170000, 70000);
    cpu_stat(&right, 70000, 0);
    fixture_current_cpu = 1;
    sched_quiesce_exited_current();
    assert(child->running_cpu == SCHED_CPU_NONE && child->cgroup);
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    sched_release_task_resources(child);
    kernel_execution_unlock_irqrestore(flags);
    fixture_current_cpu = 0;
    assert(!child->cgroup && (child->flags & TASK_FLAG_RESOURCES_RELEASED));
    control(&parent, "pids.current", "1\n", false);
    cpu_stat(&parent, 170000, 70000);

    control(root, "cgroup.procs", "0", true);
    remove_group(&right);
    remove_group(&parent);
    vfs_path_put(&left);
    vfs_path_put(&right);
    vfs_path_put(&parent);
    cgroup2_service(32);
    scheduler_ticks += 3;
    cpu_stat(root, 200000, 70000);
    parent = make_group(root, "cpu-jobs");
    cpu_stat(&parent, 0, 0);
    cpu_stat(root, 200000, 70000);
    remove_group(&parent);
    vfs_path_put(&parent);
    puts("PASS cgroup2 CPU: SMP user/system, migration, retirement, idle and deleted history");
}

/** @brief Exercise cpu.max throttling and memory.max page-charge events. */
static void check_resource_controllers(const struct path *root, struct task_struct *actor)
{
    control(root, "cgroup.controllers", "cpu memory pids\n", false);
    control(root, "cgroup.subtree_control", "+cpu +memory", true);
    struct path group = make_group(root, "limited");
    control(&group, "cgroup.controllers", "cpu memory pids\n", false);
    control(&group, "cpu.max", "1000 5000", true);
    control(&group, "cpu.max", "1000", true);
    control(&group, "cpu.max", "1000 5000\n", false);
    control(&group, "memory.max", "8192", true);
    control(&group, "memory.max", "8192\n", false);
    control(&group, "cgroup.procs", "0", true);

    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint64_t now = fair_now(), refill = UINT64_MAX;
    struct task_struct *parallel[] = {actor, actor};
    assert(cgroup2_cpu_budget(actor, now, parallel, 2, NULL) == 500);
    fixture_uptime_us += 625;
    cgroup2_account_cpu(actor, now, now + 625, false);
    assert(cgroup2_cpu_budget(actor, now + 625, NULL, 0, &refill) == 375);
    fixture_uptime_us += 375;
    cgroup2_account_cpu(actor, now + 625, now + 1000, true);
    assert(!cgroup2_cpu_budget(actor, now + 1000, NULL, 0, &refill));
    assert(refill == now + 5000);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    fixture_uptime_us += 4250;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    cgroup2_account_cpu(actor, now + 4750, now + 5250, false);
    assert(cgroup2_cpu_budget(actor, now + 5250, NULL, 0, NULL) == 500);
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    struct path cpu_stat_path;
    char cpu_stat_text[256] = {0};
    uint32_t cpu_stat_bytes = 0;
    assert(!vfs_path_lookup_child(&group, "cpu.stat", &cpu_stat_path));
    struct mount *mount = real_mount(cpu_stat_path.mnt);
    assert(!mount->ops->read(mount->context,
        vfs_path_node(&cpu_stat_path), 0, cpu_stat_text, sizeof(cpu_stat_text) - 1,
        &cpu_stat_bytes, 0));
    cpu_stat_text[cpu_stat_bytes] = 0;
    assert(strstr(cpu_stat_text, "nr_periods ") && strstr(cpu_stat_text, "nr_throttled ") &&
           strstr(cpu_stat_text, "throttled_usec "));
    vfs_path_put(&cpu_stat_path);

    uintptr_t charge = 0, rejected = 0;
    assert(cgroup2_memory_charge(actor, 1, MEMCG_ANON, &charge) && charge);
    control(&group, "memory.current", "4096\n", false);
    control(&group, "memory.max", "4097", true);
    control(&group, "memory.max", "4096\n", false);
    assert(!cgroup2_memory_charge(actor, 1, MEMCG_FILE, &rejected) && !rejected);
    control(&group, "memory.events",
        "low 0\nhigh 0\nmax 1\noom 0\noom_kill 0\noom_group_kill 0\n", false);
    control(&group, "memory.events.local",
        "low 0\nhigh 0\nmax 1\noom 0\noom_kill 0\noom_group_kill 0\n", false);
    struct cgroup *member = actor->cgroup;
    assert(cgroup2_memory_charge_belongs(charge, member));
    control(root, "cgroup.procs", "0", true);
    assert(actor->cgroup != member);
    control(&group, "memory.current", "4096\n", false);
    cgroup2_memory_uncharge(charge, 1);
    control(&group, "memory.current", "0\n", false);
    remove_group(&group);
    vfs_path_put(&group);
    puts("PASS cgroup2 cpu.max throttling and memory.max resident-page enforcement");
}

/** @brief Ensure a cgroup freezer removes CPU reservations and resumes on thaw. */
static void check_freezer(const struct path *root, struct task_struct *actor)
{
    struct path parent = make_group(root, "freeze-parent");
    struct path leaf = make_group(&parent, "freeze-leaf");
    struct path event_path;
    assert(!vfs_path_lookup_child(&parent, "cgroup.events", &event_path));
    struct mount *mount = real_mount(event_path.mnt);
    struct storage_node event_node = *vfs_path_node(&event_path);
    void *event_state = NULL;
    assert(!mount->ops->file_open(mount->context, &event_node,
                                              O_RDONLY, &event_state));
    assert(event_state);
    short ready = 0;
    uint64_t generation = 0;
    assert(mount->ops->file_poll(mount->context, &event_node,
                                            event_state, POLLPRI, false,
                                            &generation, &ready));
    assert(!(ready & POLLPRI));
    control(&leaf, "cgroup.procs", "0", true);
    assert(actor->cgroup && !actor->cgroup->freeze_effective);
    sched_set_running(actor->pid);
    assert(actor->running_cpu == 0 && actor->cgroup->running == 1);
    control(&parent, "cgroup.freeze", "1", true);
    assert(actor->cgroup->freeze_effective);
    assert(mount->ops->file_poll(mount->context, &event_node,
                                            event_state, POLLPRI, false,
                                            &generation, &ready));
    assert(ready & POLLPRI);
    char events_text[64];
    uint32_t events_length = 0;
    assert(!mount->ops->file_read(mount->context, &event_node,
        event_state, 0, events_text, sizeof(events_text), &events_length, 0));
    assert(mount->ops->file_poll(mount->context, &event_node,
                                            event_state, POLLPRI, false,
                                            &generation, &ready));
    assert(!(ready & POLLPRI));
    assert(sched_capture_current_user_frame(&actor->frame));
    assert(!sched_select_next_user());
    assert(actor->running_cpu == SCHED_CPU_NONE && actor->cgroup->running == 0);
    control(&leaf, "cgroup.events", "populated 1\nfrozen 1\n", false);
    control(&parent, "cgroup.freeze", "0", true);
    assert(!actor->cgroup->freeze_effective);
    assert(mount->ops->file_poll(mount->context, &event_node,
                                            event_state, POLLPRI, false,
                                            &generation, &ready));
    assert(ready & POLLPRI);
    mount->ops->file_close(mount->context, &event_node, event_state);
    vfs_path_put(&event_path);
    assert(sched_select_next_user() == actor);
    assert(actor->running_cpu == 0 && actor->cgroup->running == 1);
    control(root, "cgroup.procs", "0", true);
    assert(!actor->cgroup);
    remove_group(&leaf);
    remove_group(&parent);
    vfs_path_put(&leaf);
    vfs_path_put(&parent);
    puts("PASS cgroup2 freezer: inherited requests, CPU retirement and thaw");
}

/** @brief Check fork, internal publication, exit and reap against a real hierarchy. */
int main(void)
{
    next_pid = 200;
    /* Reserve PID 1 without introducing another runnable task. */
    assert(sched_create_user_task("init", RELIEFNT_USER_BASE, USER_STACK_TOP, 0, 0) == 1);
    uint32_t published = proc_created;
    int64_t actor_pid = sched_create_user_task("actor", RELIEFNT_USER_BASE, USER_STACK_TOP, 0, 0);
    assert(actor_pid > 1 && !sched_publish_user_task((uint32_t)actor_pid));
    struct task_struct *actor = sched_find((uint32_t)actor_pid);
    assert(actor && actor->state == TASK_READY && proc_created == published + 1);
    current_task[0] = actor;
    current_pid[0] = actor->pid;

    struct mount *mount = NULL;
    struct mnt_namespace ns = {0};
    struct path root;
    assert(!cgroup2_create_vfs_mount(NULL, 0, NULL, &mount));
    assert(!vfs_namespace_init(&ns, mount) && !vfs_namespace_root(&ns, &root));
    vfs_mount_put(mount);
    struct path parent = make_group(&root, "jobs");
    struct path caller = make_group(&parent, "caller");
    struct path worker = make_group(&parent, "worker");
    control(&root, "cgroup.subtree_control", "+pids", true);
    control(&parent, "cgroup.subtree_control", "+pids", true);
    control(&parent, "pids.max", "2", true);
    control(&caller, "cgroup.procs", "0", true);
    membership(actor, "0::/jobs/caller\n");

    fail_clone_setup = true;
    assert(sched_clone_current(&actor->frame, 17, 0, 0, 0, 0) == -ENOMEM);
    fail_clone_setup = false;
    control(&parent, "pids.current", "1\n", false);
    control(&parent, "pids.peak", "1\n", false);
    assert(proc_created == published + 1);

    int64_t child_pid = sched_clone_current(&actor->frame, 17, 0, 0, 0, 0);
    struct task_struct *child = child_pid > 0 ? sched_find((uint32_t)child_pid) : NULL;
    assert(child && child->state == TASK_READY && proc_created == published + 2);
    membership(child, "0::/jobs/caller\n");
    char pid[16];
    snprintf(pid, sizeof(pid), "%u", child->pid);
    control(&worker, "cgroup.procs", pid, true);
    assert(sched_clone_current(&actor->frame, 17, 0, 0, 0, 0) == -EAGAIN);
    control(&parent, "pids.current", "2\n", false);
    control(&parent, "pids.peak", "2\n", false);
    control(&parent, "pids.events.local", "max 1\n", false);
    control(&caller, "pids.events", "max 0\n", false);

    int64_t draft = sched_create_user_task("draft", RELIEFNT_USER_BASE, USER_STACK_TOP, actor->pid, 0);
    assert(draft > 0 && !sched_wait_reap(actor->pid, (int32_t)draft, LINUX_WEXITED, NULL, NULL));
    assert(sched_publish_user_task((uint32_t)draft) == -EAGAIN);
    sched_exit((uint32_t)draft, 127);
    control(&parent, "pids.current", "2\n", false);
    control(&parent, "pids.events", "max 2\n", false);

    sched_exit((uint32_t)child_pid, 23);
    control(&worker, "cgroup.events", "populated 0\nfrozen 0\n", false);
    control(&worker, "pids.current", "1\n", false);
    int status = 0;
    assert(sched_wait_reap(actor->pid, (int32_t)child_pid, LINUX_WEXITED | LINUX_WNOWAIT,
                           &status, NULL) == child_pid && status == 23 << 8);
    assert(sched_clone_current(&actor->frame, 17, 0, 0, 0, 0) == -EAGAIN);
    remove_group(&worker);
    membership(child, "0::/jobs/worker (deleted)\n");

    /* A retained zombie is not a valid source of membership at publication. */
    draft = sched_create_user_task("root-fallback", RELIEFNT_USER_BASE, USER_STACK_TOP,
                                  (uint32_t)child_pid, 0);
    assert(draft > 0 && !sched_publish_user_task((uint32_t)draft));
    membership(sched_find((uint32_t)draft), "0::/\n");
    sched_exit((uint32_t)draft, 0);
    assert(sched_wait_reap(actor->pid, (int32_t)child_pid, LINUX_WEXITED,
                           &status, NULL) == child_pid && !sched_find((uint32_t)child_pid));
    control(&parent, "pids.current", "1\n", false);

    draft = sched_create_user_task("published", RELIEFNT_USER_BASE, USER_STACK_TOP, actor->pid, 0);
    assert(draft > 0 && !sched_publish_user_task((uint32_t)draft));
    membership(sched_find((uint32_t)draft), "0::/jobs/caller\n");
    control(&caller, "pids.current", "2\n", false);
    sched_exit((uint32_t)draft, 0);
    control(&caller, "pids.current", "1\n", false);
    control(&root, "cgroup.procs", "0", true);
    remove_group(&caller);
    remove_group(&parent);
    vfs_path_put(&worker);
    vfs_path_put(&caller);
    vfs_path_put(&parent);
    check_cpu_accounting(&root, actor);
    check_resource_controllers(&root, actor);
    check_freezer(&root, actor);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    cgroup2_service(16);
    sched_exit(actor->pid, 0);
    sched_quiesce_exited_current();
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    sched_release_task_resources(actor);
    kernel_execution_unlock_irqrestore(flags);
    for (uint32_t i = 0; i < task_count; ++i) {
        put_files_struct(tasks[i]->files);
        if (tasks[i]->signal)
            put_signal_struct(tasks[i]->signal);
        exit_task_namespaces(tasks[i]);
        sched_task_identity_detach(tasks[i]);
        if (tasks[i] != &init_task_storage.task)
            free(tasks[i]);
    }
    free(tasks);
    tasks = NULL;
    current_task[0] = NULL;
    puts("PASS cgroup2 real scheduler: ancestor admission, clone rollback, launch, exit, WNOWAIT and reap");
    return 0;
}
