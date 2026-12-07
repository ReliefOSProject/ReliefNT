/* Production SHM registry, scheduler VMA hooks, memory syscalls and page tables.
 * Only CPU/physical allocator/user address boundaries are replaced by host code. */
#define RELIEFNT_TEST_REAL_SYSV_SHM
#define RELIEFNT_TEST_EXEC_EXIT_BOUNDARY
/* The paging fixture supplies the physical translation boundary below. */
#define AUDIO_FIXTURE_CUSTOM_MM_TRANSLATION
#define main audio_device_shm_fixture_main
#include <reliefnt/graphics_service.h>
#include "audio_device_test.c"
#undef main
#undef AUDIO_FIXTURE_CUSTOM_MM_TRANSLATION
static int shm_physical_budget = -1;
static bool shm_physical_gate(void)
{
    if (!shm_physical_budget) return false;
    if (shm_physical_budget > 0) --shm_physical_budget;
    return true;
}
#define RELIEFNT_TEST_PAGE_ALLOC_GATE shm_physical_gate
/* audio_fixture.h already includes the real kernel spinlock implementation. */
#define RELIEFNT_PAGING_FIXTURE_EXTERNAL_SPINLOCKS
#define main paging_shm_fixture_main
#include "paging_protection_test.c"
#undef main
#undef RELIEFNT_PAGING_FIXTURE_EXTERNAL_SPINLOCKS
#undef RELIEFNT_TEST_PAGE_ALLOC_GATE
#include "modules/user_memory.h"
#include "../../fs/vfs/mount_internal.h"
#include "../../kernel/syscall/io/vector_internal.h"

/* The fault dispatcher links file branches which this SysV fixture never enters. */
/** @brief Reject unexpected file reads. @param path File. @param offset Offset.
 * @param buffer Destination. @param capacity Bytes. @param read Output. @return Never returns.
 */
int vfs_path_read(const struct vfs_path *path, uint64_t offset, void *buffer,
                  uint32_t capacity, uint32_t *read)
{ (void)path; (void)offset; (void)buffer; (void)capacity; (void)read; abort(); }
/** @brief Reject unexpected storage I/O. @param enabled Async setting. */
void storage_set_io_async_context(bool enabled) { (void)enabled; abort(); }
/** @brief Reject unexpected storage error. @param ret Status. @return Never returns. */
int storage_errno(int ret) { (void)ret; abort(); }
/** @brief Reject unexpected tmpfs I/O. @param node File. @param offset Offset.
 * @param phys Output. @return Never returns.
 */
int storage_tmpfs_get_page(const struct storage_node *node, uint64_t offset, uint64_t *phys)
{ (void)node; (void)offset; (void)phys; abort(); }
/** @brief Reject unexpected cache I/O. @param node File. @param offset Offset.
 * @param loader Loader. @param context State. @param phys Output. @return Never returns.
 */
int page_cache_load_fault(const struct storage_node *node, uint64_t offset,
                    page_cache_loader loader, void *context, uint64_t *phys)
{ (void)node; (void)offset; (void)loader; (void)context; (void)phys; abort(); }
/** @brief Reject unexpected loader entry. @param flags Saved state output. */
void userland_loader_lock(uint64_t *flags) { (void)flags; abort(); }
/** @brief Reject unexpected loader exit. @param flags Saved state. */
void userland_loader_unlock(uint64_t flags) { (void)flags; abort(); }
/** @brief Reject unexpected logs. @param level Severity. @param format Message format. */
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; abort(); }

static int shm_fail_heap = -1, shm_fail_page = -1;
static unsigned shm_heap_live;
static void *shm_test_malloc(size_t size)
{
    if (!shm_fail_heap) return NULL;
    if (shm_fail_heap > 0) --shm_fail_heap;
    void *p = kernel_malloc(size);
    if (p) ++shm_heap_live;
    return p;
}
static void shm_test_free(void *p)
{
    if (p) { assert(shm_heap_live); --shm_heap_live; }
    kernel_free(p);
}
static uint64_t shm_test_page(void)
{
    if (!shm_fail_page) return 0;
    if (shm_fail_page > 0) --shm_fail_page;
    uint64_t p = mm_alloc_page();
    memset(mm_phys_to_virt(p), 0xa5, 4096); /* Production must zero it. */
    return p;
}
#define kernel_malloc shm_test_malloc
#define kernel_free shm_test_free
#define mm_alloc_page shm_test_page
#include "../../kernel/syscall/ipc/sysv_shm.c"
#undef kernel_malloc
#undef kernel_free
#undef mm_alloc_page

void storage_inode_retain(struct storage_inode_ref *inode) { assert(!inode); }
int storage_inode_put(struct storage_inode_ref *inode) { assert(!inode); return 0; }
void storage_inode_allow_write(struct storage_inode_ref *inode){assert(!inode);}
int storage_inode_deny_write(struct storage_inode_ref *inode){assert(!inode);return -1;}
/* This SHM fixture covers ordinary shared pages and never maps a DRM BO. */
static struct task_file borrowed_mapping;
struct task_file *task_file_get(struct task_file *description)
{
    if(description){assert(description==&borrowed_mapping);++description->references;}
    return description;
}
void task_file_put(struct task_file *description)
{if(description){assert(description==&borrowed_mapping && description->references);--description->references;}}

/* Only the focused successful clone below admits these resource-free
 * boundaries. All original rollback cases still abort if they reach them. */
static bool empty_clone_boundary;
#ifdef TASK8_FIX3_DEVICE_FORK
static bool fix3_fail_clone_after_vmas;
#endif
void arch_fpu_save(void *state) { (void)state; }
uint64_t time_uptime_ms(void) { return 1000; }
uint64_t mm_total_memory_kib(void) { return 1024 * 1024; }
int syscall_clone_task_files(const struct task *parent, struct task *child)
{
    assert(empty_clone_boundary && parent && child && !parent->shared_files && !child->shared_files);
    assert(!parent->file_extra_count && !parent->pty_fd_count && !child->file_extra_count && !child->pty_fd_count);
    for(uint32_t i=0;i<SCHED_TASK_FILE_MAX;++i)assert(!parent->files[i].used && !child->files[i].used);
    return 0;
}
void syscall_release_task_files(struct task *task)
{
    assert(empty_clone_boundary && task && !task->shared_files && !task->file_extra_count && !task->pty_fd_count);
    for(uint32_t i=0;i<SCHED_TASK_FILE_MAX;++i)assert(!task->files[i].used);
}
/* The focused exec has one thread and no descriptors, pending I/O, futex or
 * shared signal state. Keep the real exec/FS transitions; abort if its unrelated
 * teardown would need resources this fixture does not provide. */
static void fixture_exec_other_exit(uint32_t pid, uint64_t code)
{ (void)pid; (void)code; abort(); }
int syscall_unshare_task_files(struct task *task)
{
    assert(task && !task->shared_files);
    for (uint32_t i=0;i<SCHED_TASK_FILE_MAX;++i) assert(!task->files[i].used);
    assert(!task->file_extra_count);
    return 0;
}
void storage_drain_task_io(uint32_t pid)
{ assert(sched_current_task() && sched_current_task()->pid == pid); }
void futex_task_exit(struct task *task)
{ assert(task && !task->futex_state && !task->futex_next && !task->futex_waitv_count); }
void kernel_signal_detach_process(struct task *task)
{ assert(task && !task->shared_process_pending && !task->shared_process_signal_queue); }
void kernel_signal_timer_release(struct kernel_sigqueue_entry *entry, bool discard)
{ (void)entry; (void)discard; abort(); }
int task_sysv_sem_clone(struct task *parent, struct task *child, uint64_t flags)
{
    assert(empty_clone_boundary && parent && child && !parent->sysv_undo && !child->sysv_undo);
#ifndef TASK8_CLONE_TID_TEST
    assert(flags==17 || flags==(CLONE_FS|17));
#else
    (void)flags;
#endif
#ifdef TASK8_FIX3_DEVICE_FORK
    if(fix3_fail_clone_after_vmas)return -LINUX_ENOMEM;
#endif
    return 0;
}
int user_copy_to_task(struct task *task, uint64_t address, const void *source, uint64_t size)
{
#ifdef TASK8_CLONE_TID_TEST
    if(task!=sched_current_task()) {
        for(uint64_t done=0;done<size;) {
            uint64_t phys=address_space_user_page_phys(sched_task_as(task),address+done);
            if(!phys)return -LINUX_EFAULT;
            uint64_t offset=(address+done)&4095u,take=4096-offset;
            if(take>size-done)take=size-done;
            memcpy((uint8_t *)mm_phys_to_virt(phys)+offset,(const uint8_t *)source+done,take);done+=take;
        }
        return 0;
    }
#else
    assert(task == sched_current_task());
#endif
    if (!user_range_writable(address, size)) return -LINUX_EFAULT;
    memcpy((void *)(uintptr_t)address, source, size);
    return 0;
}
static unsigned live_pages(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < 1024; ++i) n += !!pages[i].refs;
    return n;
}
static unsigned fs_backend_pins;
static int fs_lookup(void *context,const struct storage_node *parent,const char *name,
                       struct storage_node *out)
{ (void)context;(void)parent;(void)name;(void)out;return -LINUX_ENOENT; }
static int fs_retain(void *context,const struct storage_node *node,void **pin)
{ (void)context;(void)node;++fs_backend_pins;*pin=&fs_backend_pins;return 0; }
static void fs_release(void *context,const struct storage_node *node,void *pin)
{ (void)context;(void)node;assert(pin==&fs_backend_pins && fs_backend_pins);--fs_backend_pins; }
static bool fs_same(void *context,const struct storage_node *a,const struct storage_node *b)
{ (void)context;return a->first_cluster==b->first_cluster; }
static const struct vfs_backend_ops fs_ops={
    .lookup=fs_lookup,.retain=fs_retain,.release=fs_release,.same_node=fs_same
};
static int64_t get(int key, uint64_t bytes, unsigned flags)
{ return syscall_sysv_shm(__NR_shmget, (uint32_t)key, bytes, flags); }
static int64_t ctl(int id, int command, void *out)
{ return syscall_sysv_shm(__NR_shmctl, (uint32_t)id, (uint32_t)command, (uintptr_t)out); }
static int64_t attach(int id, uint64_t address, unsigned flags)
{ return syscall_sysv_shm(__NR_shmat, (uint32_t)id, address, flags); }
static int64_t detach(uint64_t address)
{ return syscall_sysv_shm(__NR_shmdt, address, 0, 0); }

/* Exercise the actual copy_process path with real page tables, SHM VMA
 * ownership and mount pins. Pending syscall metadata is exclusively parent
 * owned, even though the child inherits real root/cwd and shared data pages. */
static void clone_pending_operands(struct task *parent,struct task *child,struct vfs_namespace *ns)
{
    struct task_vma *locked = NULL;
    for (unsigned i = 0; i < SCHED_TASK_VMA_MAX; ++i)
        if (parent->vmas[i].used) { locked = &parent->vmas[i]; break; }
    assert(locked);
    locked->flags |= TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_LOCKONFAULT;
    struct task_vma *extra = sched_task_vma_at(parent, SCHED_TASK_VMA_MAX);
    assert(extra);
    *extra = (struct task_vma){.used = 1, .start = 0x71000000, .end = 0x71001000,
        .prot = 3, .max_prot = 3, .flags = TASK_VMA_FLAG_ANON | TASK_VMA_FLAG_PRIVATE |
                                              TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_LOCKONFAULT};
    assert(!mm_context_ensure(sched_task_as(parent)));
    mm_context_set_lock_flags(sched_task_as(parent), LINUX_MCL_FUTURE | LINUX_MCL_ONFAULT);
    struct task_vector_state *vector=kernel_malloc(sizeof(*vector)+sizeof(struct iovec));assert(vector);
    *vector=(struct task_vector_state){.number=__NR_readv,.count=1,.completed=3,.requested=7};
    char *name=kernel_malloc(32);assert(name);strcpy(name,"original-owned-operand");
    parent->vector_io=vector;parent->syscall_file=&borrowed_mapping;
    parent->regular_io.active=true;parent->regular_io.done=1;
    parent->lookup_scope=(struct task_lookup_scope){.armed=true,.number=__NR_openat,.cursor=1,
        .ns=vfs_namespace_get(ns)};
    struct task_lookup_path *operand=&parent->lookup_scope.paths[0];operand->name=name;operand->complete=true;
    vfs_path_get(&parent->fs_paths.root,&operand->root);vfs_path_get(&parent->fs_paths.cwd,&operand->start);
    vfs_path_get(&parent->fs_paths.root,&operand->result.path);assert(ns->root->references==6);
    unsigned pages_before=live_pages(),heap_before=shm_heap_live;
    for(unsigned mode=0;mode<4;++mode) {
        if(mode==0)shm_physical_budget=0;
        if(mode==1)shm_fail_heap=0;
        empty_clone_boundary=mode>=2;
        uint64_t flags=mode==3 ? CLONE_FS|17 : 17;
        int64_t pid=sched_clone_current(&parent->frame,flags,0,0,0,0);
        shm_physical_budget=-1;shm_fail_heap=-1;
        assert(!child->vector_io && !child->syscall_file && !child->regular_io.active && !child->regular_io.done);
        assert(!child->lookup_scope.armed && !child->lookup_scope.ns &&
            !child->lookup_scope.paths[0].name && !child->lookup_scope.paths[0].root.mount &&
            !child->lookup_scope.paths[0].start.mount && !child->lookup_scope.paths[0].result.path.mount);
        assert(parent->vector_io==vector && vector->completed==3 && parent->syscall_file==&borrowed_mapping &&
            parent->regular_io.active && parent->regular_io.done==1 && borrowed_mapping.references==1);
        assert(parent->lookup_scope.armed && operand->name==name && !strcmp(name,"original-owned-operand") &&
            operand->root.mount==ns->root && operand->start.mount==ns->root && operand->result.path.mount==ns->root);
        if(mode<2)assert(pid==-LINUX_ENOMEM && ns->root->references==6 && ns->references==2);
        else {
            assert(pid>0 && child->pid==(uint32_t)pid && child->state==TASK_READY);
            for (uint32_t i = 0; i < sched_task_vma_capacity(child); ++i) {
                struct task_vma *v = sched_task_vma_at(child, i);
                if (v && v->used)
                    assert(!(v->flags & (TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_LOCKONFAULT)));
            }
            assert(!mm_lock_flags(sched_task_as(child)));
            assert(mm_lock_flags(sched_task_as(parent)) == (LINUX_MCL_FUTURE | LINUX_MCL_ONFAULT));
            assert(sched_task_namespace(child)==ns && sched_task_paths(child)->root.mount==ns->root &&
                sched_task_paths(child)->cwd.mount==ns->root);
            if(mode==3)assert(child->shared_fs==parent->shared_fs && parent->shared_fs->references==2 && ns->root->references==6);
            else assert(!child->shared_fs && ns->root->references==8);
            assert(ns->references==(mode==3 ? 2 : 3));
            syscall_release_task_files(child);address_space_destroy(sched_task_as(child));sched_task_vma_release(child);
            sched_task_fs_release(child);task_groups_release(child);
            kernel_free(child->exec_argv);kernel_free(child->exec_envp);kernel_free(child->exec_data);
            sched_task_identity_detach(child);
            task_zero(child);child->state=TASK_EXITED;child->running_cpu=SCHED_CPU_NONE;child->flags=TASK_FLAG_RESOURCES_RELEASED;
            if (parent->shared_fs) {
                sched_task_fs_release(parent);
                parent->fs_paths.ns=vfs_namespace_get(ns);
                vfs_path_get(&operand->root, &parent->fs_paths.root);
                vfs_path_get(&operand->start, &parent->fs_paths.cwd);
            }
            assert(ns->root->references==6 && ns->references==2);
        }
        empty_clone_boundary=false;assert(live_pages()==pages_before && shm_heap_live==heap_before);
    }
    vfs_path_put(&operand->root);vfs_path_put(&operand->start);vfs_path_put(&operand->result.path);
    vfs_namespace_put(parent->lookup_scope.ns);
    kernel_free(name);kernel_free(vector);parent->lookup_scope=(struct task_lookup_scope){0};
    parent->vector_io=NULL;parent->syscall_file=NULL;parent->regular_io.active=false;parent->regular_io.done=0;
    locked->flags &= ~(TASK_VMA_FLAG_LOCKED | TASK_VMA_FLAG_LOCKONFAULT);
    *sched_task_vma_at(parent, SCHED_TASK_VMA_MAX) = (struct task_vma){0};
    mm_context_set_lock_flags(sched_task_as(parent), 0);
    assert(ns->root->references==3 && ns->references==1);
    puts("PASS actual fork/CLONE_FS: graph and path ownership, rollback, and no inherited pending operands");
}

/** @brief Exercise real UID/GID maps at shmctl input and output boundaries.
 * @param parent Execution-owned fixture task, restored to initial credentials.
 */
static void check_shm_namespace_permissions(struct task *parent)
{
    struct task root = {.cap_effective = UINT64_MAX};
    struct user_namespace *ns;
    struct user_namespace_file file;
    uint32_t written;
    const char uid_map[] = "0 1000 8\n", gid_map[] = "40 100 8\n";
    assert(!user_namespace_create(&root, &ns));
    assert(!user_namespace_file_open(ns, &root, USER_NAMESPACE_UID_MAP, true, &file));
    assert(!user_namespace_file_write(&file, &root, 0, uid_map, sizeof(uid_map) - 1, &written));
    user_namespace_file_close(&file);
    assert(!user_namespace_file_open(ns, &root, USER_NAMESPACE_GID_MAP, true, &file));
    assert(!user_namespace_file_write(&file, &root, 0, gid_map, sizeof(gid_map) - 1, &written));
    user_namespace_file_close(&file);
    parent->user_ns = ns;
    parent->euid = 1000;
    parent->egid = parent->fsgid = 100;
    parent->cap_effective = UINT64_MAX;
    int id = get(IPC_PRIVATE, 4096, 0600);
    assert(id >= 0);
    assert(!ctl(id, SHM_LOCK, NULL));
    struct shmid64_ds output, input, before;
    const int commands[] = {IPC_STAT, SHM_STAT, SHM_STAT_ANY};
    int slot = id & IPC_ID_MASK;
    for (unsigned i = 0; i < 3; ++i) {
        assert(ctl(i ? slot : id, commands[i], &output) == (i ? id : 0));
        assert(output.shm_perm.uid == 0 && output.shm_perm.cuid == 0);
        assert(output.shm_perm.gid == 40 && output.shm_perm.cgid == 40);
    }
    input = output;
    input.shm_perm.uid = 2;
    input.shm_perm.gid = 42;
    input.shm_perm.cuid = input.shm_perm.cgid = UINT32_MAX;
    input.shm_perm.mode = 04755;
    assert(!ctl(id, IPC_SET, &input));
    assert(!ctl(id, IPC_STAT, &before));
    assert(before.shm_perm.uid == 2 && before.shm_perm.gid == 42);
    assert(before.shm_perm.cuid == 0 && before.shm_perm.cgid == 40);
    assert(before.shm_perm.mode == (SYSV_SHM_LOCKED | 0755));
    parent->user_ns = NULL;
    assert(!ctl(id, IPC_STAT, &output));
    assert(output.shm_perm.uid == 1002 && output.shm_perm.gid == 102);
    assert(output.shm_perm.cuid == 1000 && output.shm_perm.cgid == 100);
    parent->user_ns = ns;
    const uint32_t invalid[] = {64, UINT32_MAX};
    for (unsigned i = 0; i < 2; ++i) {
        input = before;
        input.shm_perm.uid = invalid[i];
        input.shm_perm.gid = 43;
        input.shm_perm.mode = 0;
        assert(ctl(id, IPC_SET, &input) == -LINUX_EINVAL);
        assert(!ctl(id, IPC_STAT, &output) && !memcmp(&before, &output, sizeof(output)));
        input.shm_perm.uid = 3;
        input.shm_perm.gid = invalid[i];
        assert(ctl(id, IPC_SET, &input) == -LINUX_EINVAL);
        assert(!ctl(id, IPC_STAT, &output) && !memcmp(&before, &output, sizeof(output)));
    }
    assert(ctl(id, IPC_STAT, (void *)1) == -LINUX_EFAULT);
    parent->euid = 9000;
    assert(ctl(id, IPC_RMID, NULL) == -LINUX_EPERM);
    parent->euid = 1000;
    assert(!ctl(id, IPC_RMID, NULL));
    parent->user_ns = NULL;
    parent->euid = 5000;
    parent->egid = parent->fsgid = 500;
    id = get(IPC_PRIVATE, 4096, 0600);
    assert(id >= 0);
    parent->user_ns = ns;
    assert(ctl(id & IPC_ID_MASK, SHM_STAT_ANY, &output) == id);
    assert(output.shm_perm.uid == 65534 && output.shm_perm.cuid == 65534);
    assert(output.shm_perm.gid == 65534 && output.shm_perm.cgid == 65534);
    assert(!ctl(id, IPC_RMID, NULL));
    parent->user_ns = NULL;
    parent->euid = 1000;
    parent->egid = parent->fsgid = 100;
    parent->cap_effective = 0;
    user_namespace_put(ns);
    assert(!shm_heap_live && !live_pages());
}


#ifdef TASK8_CLONE_TID_TEST
int inherited_task8_sysv_shm_main(void)
#else
int main(void)
#endif
{
    struct task defaults = {0};
    task_init_limits(&defaults);
    assert(defaults.limits.memlock.rlim_cur == 8 * 1024 * 1024 &&
        defaults.limits.memlock.rlim_max == 8 * 1024 * 1024);
    struct sched_task_object parent_object = {0}, child_object = {0};
    struct task *parent = &parent_object.task;
    struct task *child = &child_object.task;
    task_zero(parent);
    task_zero(child);
    parent->pid = parent->tgid = 801;
    parent->kind = TASK_KIND_USER;
    parent->euid = 1000; parent->egid = 100; parent->fsgid = 100;
    child->pid = child->tgid = 802;
    child->kind = TASK_KIND_USER;
    child->euid = 1000; child->egid = 100; child->fsgid = 100;
    struct task *entries[] = {parent, child};
    tasks = entries; task_count = task_capacity = 2; current_pid[0] = parent->pid;
    /* A proc inode may outlive a recycled task slot/PID. Its retained identity
     * must become dead rather than start naming the next task in that slot. */
    struct task_identity *old_identity=NULL;
    assert(!sched_task_identity_get(child,&old_identity));
    assert(sched_task_identity_task(old_identity)==child);
    child->state=TASK_EXITED;child->flags=TASK_FLAG_RESOURCES_RELEASED;
    child->running_cpu=SCHED_CPU_NONE;
    assert(alloc_task_slot()==child);
    assert(!sched_task_identity_task(old_identity));
    child->pid=child->tgid=802;child->kind=TASK_KIND_USER;
    child->euid=1000;child->egid=child->fsgid=100;
    struct task_identity *new_identity=NULL;
    assert(!sched_task_identity_get(child,&new_identity) && new_identity!=old_identity);
    sched_task_identity_put(old_identity);sched_task_identity_put(new_identity);
    sched_task_identity_detach(child);
    parent->limits.as.rlim_cur = child->limits.as.rlim_cur = LINUX_RLIM_INFINITY;
    parent->limits.memlock.rlim_cur = child->limits.memlock.rlim_cur = 65536;
    nx_enabled = true;
    assert(address_space_create(sched_task_as(parent)));
    unsigned empty = live_pages();
    assert(get(IPC_PRIVATE, 0, 0600) == -LINUX_EINVAL);
    assert(get(0x1123, 0, 0) == -LINUX_ENOENT);
    assert(get(IPC_PRIVATE, UINT64_MAX, 0600) == -LINUX_EINVAL);
    shm_fail_heap = 0;
    assert(get(IPC_PRIVATE, 4096, 0600) == -LINUX_ENOMEM);
    shm_fail_heap = 1;
    assert(get(IPC_PRIVATE, 4096, 0600) == -LINUX_ENOMEM);
    shm_fail_heap = -1;
    assert(live_pages() == empty && !shm_heap_live && !initial_shared_memory.ids.count);
    int id = (int)get(0x1123, 3 * 4096 - 1, IPC_CREAT | 0600);
    assert(id >= 0 && get(0x1123, 0, 0) == id);
    assert(get(0x1123, 20000, IPC_CREAT | IPC_EXCL) == -LINUX_EEXIST);
    assert(get(0x1123, 20000, 0) == -LINUX_EINVAL);
    struct shmid64_ds stat;
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_segsz == 12287 && !stat.shm_nattch);
    assert(ctl(id, IPC_STAT | 0x100, &stat) == -LINUX_EINVAL);
    assert(ctl(id, IPC_STAT, (void *)1) == -LINUX_EFAULT);
    assert(attach(id, 1, 0) == -LINUX_EINVAL);
    assert(attach(id, 0, SHM_REMAP) == -LINUX_EINVAL);
    shm_fail_heap = 0;
    assert(attach(id, 0, 0) == -LINUX_ENOMEM);
    shm_fail_heap = -1;
    long base = attach(id, 0, 0);
    assert(base > 0 && !ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    struct shm_info initial_info;
    assert(ctl(0, SHM_INFO, &initial_info) >= 0 && !initial_info.shm_rss && initial_info.shm_tot == 3);
    assert(!address_space_user_page_phys(sched_task_as(parent), base));
    shm_fail_page = 0;
    assert(!syscall_handle_task_page_fault(parent, base, 6));
    shm_fail_page = -1;
    assert(syscall_handle_task_page_fault(parent, base, 6));
    uint64_t backing = address_space_user_page_phys(sched_task_as(parent), base);
    assert(backing && address_space_user_page_writable(sched_task_as(parent), base));
    for (unsigned i = 0; i < 4096; ++i) assert(!((uint8_t *)mm_phys_to_virt(backing))[i]);
    *(uint8_t *)mm_phys_to_virt(backing) = 0x4d;
    /* Discard drops this attachment's PTE, while the segment remains owner. */
    assert(syscall_mm_madvise((uint64_t)base, 4096, LINUX_MADV_DONTNEED) == 0);
    assert(!address_space_user_page_phys(sched_task_as(parent), base));
    assert(syscall_handle_task_page_fault(parent, base, 6));
    assert(address_space_user_page_phys(sched_task_as(parent), base) == backing);
    assert(*(uint8_t *)mm_phys_to_virt(backing) == 0x4d);
    child->state = TASK_EXITED; child->running_cpu = SCHED_CPU_NONE;
    child->flags = TASK_FLAG_RESOURCES_RELEASED;
    borrowed_mapping=(struct task_file){.used=1,.references=1};
    struct vfs_namespace namespace={0};struct vfs_mount *root_mount=NULL;
    struct storage_node root_node={.type=RELIEFOS_FS_TYPE_DIR,.first_cluster=1};
    assert(!vfs_mount_new(&fs_ops,NULL,NULL,&root_node,&root_mount));
    assert(!vfs_namespace_init(&namespace,root_mount));vfs_mount_put(root_mount);
    assert(!sched_task_fs_start(parent,&namespace));
    assert(namespace.root->references==3 && fs_backend_pins==1);
    clone_pending_operands(parent,child,&namespace);
    /* Exec stages scalar credentials independently of root/cwd ownership.
     * Copying creds must neither borrow destination handles nor replace the
     * live task's FS pins when prepared credentials are committed. */
    struct task staged_exec={0};staged_exec.credentials=parent->credentials;
    sched_task_fs_inherit(&staged_exec,parent);
    assert(sched_task_namespace(&staged_exec)==&namespace && namespace.references==2 && namespace.root->references==5);
    parent->credentials=staged_exec.credentials;
    sched_task_fs_release(&staged_exec);
    assert(namespace.references==1 && namespace.root->references==3 && parent->fs_paths.root.mount==namespace.root &&
        parent->fs_paths.cwd.mount==namespace.root);

    parent->vmas[SCHED_TASK_VMA_MAX-1]=(struct task_vma){.used=1,
        .flags=TASK_VMA_FLAG_FILE|TASK_VMA_FLAG_MMAP,.mapping_file=&borrowed_mapping,
        .start=0x70000000,.end=0x70001000};
    shm_physical_budget = 0;
    assert(sched_clone_current(&parent->frame, 17, 0, 0, 0, 0) == -LINUX_ENOMEM);
    shm_physical_budget = -1;
    assert(borrowed_mapping.references==1); /* Failure never owned the parent's file pin. */
    assert(namespace.root->references==3 && parent->fs_paths.root.mount && parent->fs_paths.cwd.mount);
    assert(!child->fs_paths.root.mount && !child->fs_paths.cwd.mount && !child->shared_fs);
    assert(!task_promote_shared(parent,CLONE_FS));
    assert(parent->shared_fs && parent->shared_fs->references==1);
    assert(!parent->fs_paths.ns && !parent->fs_paths.root.mount && !parent->fs_paths.cwd.mount);
    struct task fs_sibling={.shared_fs=parent->shared_fs};++fs_sibling.shared_fs->references;
    assert(!sched_prepare_exec_current(parent));
    assert(parent->shared_fs == fs_sibling.shared_fs);
    assert(sched_task_paths(parent)->root.mount == namespace.root &&
           sched_task_paths(parent)->cwd.mount == namespace.root);
    assert(fs_sibling.shared_fs->references == 2 && namespace.root->references == 3);
    sched_task_fs_release(parent);
    assert(fs_sibling.shared_fs->references==1 && namespace.root->references==3);
    assert(sched_task_namespace(&fs_sibling)==&namespace && namespace.references==1 &&
           sched_task_paths(&fs_sibling)->root.mount==namespace.root);
    sched_task_fs_release(&fs_sibling);
    assert(namespace.root->references==1 && !namespace.references);
    /* Exec by the last CLONE_FS holder preserves root/cwd and umask. */
    assert(!sched_task_fs_start(parent,&namespace));
    task_copy_cwd(parent,"/kept");
    task_copy_identity_text(parent->root_dir,sizeof(parent->root_dir),"/private");
    parent->umask=0027;
    assert(!task_promote_shared(parent,CLONE_FS));
    assert(!sched_prepare_exec_current(parent));
    assert(namespace.root->references==3 && namespace.references==1);
    assert(!strcmp(sched_task_cwd(parent), "/kept") &&
           !strcmp(sched_task_root(parent), "/private") && *sched_task_umask(parent) == 0027);
    sched_task_fs_release(parent);
    assert(namespace.root->references==1 && !vfs_namespace_destroy(&namespace) && !fs_backend_pins);
    task_file_put(&borrowed_mapping);parent->vmas[SCHED_TASK_VMA_MAX-1]=(struct task_vma){0};
    assert(child->running_cpu == SCHED_CPU_NONE);
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    assert(parent->vmas[0].sysv_shm_attachment &&
        parent->vmas[0].sysv_shm_attachment->pieces == 1);
    shm_fail_heap = 0;
    assert(sched_clone_current(&parent->frame, 17, 0, 0, 0, 0) == -LINUX_ENOMEM);
    shm_fail_heap = -1;
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    child->pid = child->tgid = 802; child->kind = TASK_KIND_USER;
    child->state = TASK_READY;
    child->euid = 1000; child->egid = 100;
    assert(address_space_clone_cow(sched_task_as(parent), sched_task_as(child)));
    for (unsigned i = 0; i < SCHED_TASK_VMA_MAX; ++i) if (parent->vmas[i].used) {
        child->vmas[i] = parent->vmas[i]; child->vmas[i].sysv_shm_attachment = NULL;
        assert(!sysv_shm_vma_clone(child, &child->vmas[i], &parent->vmas[i]));
    }
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 2);
    assert(address_space_user_page_phys(sched_task_as(child), base) == backing);
    assert(!address_space_handle_cow_fault(sched_task_as(child), base));
    *(uint8_t *)mm_phys_to_virt(
        address_space_user_page_phys(sched_task_as(child), base)) = 0x2a;
    assert(*(uint8_t *)mm_phys_to_virt(backing) == 0x2a);
    current_pid[0] = child->pid;
    assert(!detach(base));
    sched_task_vma_release(child); address_space_destroy(sched_task_as(child));
    current_pid[0] = parent->pid;
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1 && stat.shm_dtime);
    long readonly = attach(id, 0, SHM_RDONLY);
    assert(readonly > 0 && !address_space_user_page_writable(sched_task_as(parent), readonly));
    child->state = TASK_EXITED; child->running_cpu = SCHED_CPU_NONE;
    child->flags = TASK_FLAG_RESOURCES_RELEASED;
    shm_fail_heap = 1;
    assert(sched_clone_current(&parent->frame, 17, 0, 0, 0, 0) == -LINUX_ENOMEM);
    shm_fail_heap = -1;
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 2);
    child->pid = child->tgid = 802; child->kind = TASK_KIND_USER; child->state = TASK_READY;
    assert(syscall_mm_mprotect(readonly, 4096, 3) == -LINUX_EACCES);
    assert(!detach(readonly));
    assert(!syscall_mm_mprotect(base + 4096, 4096, LINUX_PROT_NONE));
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 3);
    assert(syscall_handle_task_page_fault(parent, base + 8192, 6));
    uint64_t right_backing = address_space_user_page_phys(sched_task_as(parent), base + 8192);
    assert(right_backing && right_backing != backing);
    *(uint8_t *)mm_phys_to_virt(right_backing) = 0x85;
    assert(!syscall_mm_madvise(base + 8192, 4096, LINUX_MADV_DONTNEED));
    assert(!address_space_user_page_phys(sched_task_as(parent), base + 8192));
    assert(syscall_handle_task_page_fault(parent, base + 8192, 6));
    assert(address_space_user_page_phys(sched_task_as(parent), base + 8192) == right_backing);
    assert(*(uint8_t *)mm_phys_to_virt(right_backing) == 0x85);
    assert(address_space_clone_cow(sched_task_as(parent), sched_task_as(child)));
    struct sysv_shm_attachment *child_identity = NULL;
    for (unsigned i = 0; i < SCHED_TASK_VMA_MAX; ++i) if (parent->vmas[i].used) {
        child->vmas[i] = parent->vmas[i]; child->vmas[i].sysv_shm_attachment = NULL;
        assert(!sysv_shm_vma_clone(child, &child->vmas[i], &parent->vmas[i]));
        if (!child_identity) child_identity = child->vmas[i].sysv_shm_attachment;
        assert(child->vmas[i].sysv_shm_attachment == child_identity);
    }
    assert(child_identity && child_identity->pieces == 3);
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 6);
    struct address_space exec_replacement = {0};
    assert(address_space_create(&exec_replacement));
    sched_exec_replace_mm(child, &exec_replacement);
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 3);
    address_space_destroy(sched_task_as(child));
    assert(!syscall_mm_munmap(base + 4096, 4096));
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 2);
    assert(!ctl(id, IPC_RMID, NULL));
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_perm.key == IPC_PRIVATE);
    assert(get(0x1123, 0, 0) == -LINUX_ENOENT);
    long removed = attach(id, 0, 0);
    assert(removed > 0);
    assert(*(uint8_t *)mm_phys_to_virt(
        address_space_user_page_phys(sched_task_as(parent), removed)) == 0x2a);
    assert(!detach(removed) && !detach(base));
    assert(ctl(id, IPC_STAT, &stat) == -LINUX_EINVAL && !initial_shared_memory.ids.count && !shm_heap_live);
    assert(detach(base) == -LINUX_EINVAL);
    assert(!ctl(0, IPC_INFO, &(struct shminfo64){0}));
    struct shm_info info;
    assert(!ctl(0, SHM_INFO, &info) && !info.used_ids && !info.shm_tot);
    id = (int)get(IPC_PRIVATE, 8192, 0600);
    base = attach(id, 0, 0);
    assert(base > 0 && !ctl(id, IPC_RMID, NULL));
    assert(attach(id, base, SHM_REMAP) == base);
    assert(!detach(base) && !initial_shared_memory.ids.count && !shm_heap_live);
    id = (int)get(IPC_PRIVATE, 12288, 0600);
    base = attach(id, 0, 0);
    int replacement = (int)get(IPC_PRIVATE, 4096, 0600);
    assert(attach(replacement, base, SHM_REMAP) == base);
    assert(!detach(base));
    assert(!ctl(replacement, IPC_STAT, &stat) && !stat.shm_nattch);
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    assert(!detach(base) && !ctl(id, IPC_RMID, NULL) && !ctl(replacement, IPC_RMID, NULL));
    /* Force metadata growth while mprotect retains a VMA in the growable
     * array. ASan must catch stale pointers across scheduler reallocations. */
    for (unsigned i = 0; i < SCHED_TASK_VMA_MAX; ++i)
        parent->vmas[i] = (struct task_vma){.used = 1,
            .start = RELIEFNT_USER_BASE + i * 4096,
            .end = RELIEFNT_USER_BASE + (i + 1) * 4096};
    id = (int)get(IPC_PRIVATE, 12288, 0600);
    base = attach(id, RELIEFNT_USER_BASE + 0x400000, 0);
    assert(base > 0);
    assert(!syscall_mm_mprotect(base + 4096, 4096, LINUX_PROT_NONE));
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 3);
    assert(!detach(base) && !ctl(id, IPC_RMID, NULL));
    uint64_t crossing = RELIEFNT_USER_BASE + 24 * (2ULL * 1024ULL * 1024ULL) - 4096;
    id = (int)get(IPC_PRIVATE, 4096, 0600);
    base = attach(id, crossing, 0);
    assert(base == (long)crossing);
    assert(syscall_handle_task_page_fault(parent, base, 6));
    backing = address_space_user_page_phys(sched_task_as(parent), base);
    *(uint8_t *)mm_phys_to_virt(backing) = 0x77;
    replacement = (int)get(IPC_PRIVATE, 8192, 0600);
    unsigned before_tables = live_pages();
    shm_physical_budget = 0;
    assert(attach(replacement, base, SHM_REMAP) == -LINUX_ENOMEM);
    shm_physical_budget = -1;
    assert(live_pages() == before_tables &&
        address_space_user_page_phys(sched_task_as(parent), base) == backing &&
        *(uint8_t *)mm_phys_to_virt(backing) == 0x77);
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    assert(!ctl(replacement, IPC_STAT, &stat) && !stat.shm_nattch);
    assert(!detach(base) && !ctl(id, IPC_RMID, NULL) && !ctl(replacement, IPC_RMID, NULL));
    memset(parent->vmas, 0, sizeof(parent->vmas));
    id = (int)get(IPC_PRIVATE, 4096, 0600);
    assert(!ctl(id, SHM_LOCK, NULL));
    parent->limits.memlock.rlim_cur = 0;
    assert(ctl(id, SHM_LOCK, NULL) == -LINUX_EPERM);
    assert(!ctl(id, SHM_UNLOCK, NULL) && !ctl(id, IPC_RMID, NULL));
    parent->limits.memlock.rlim_cur = 65536;
    id = (int)get(0x5566, 8192, IPC_CREAT | 0640 | SHM_NORESERVE);
    assert(id >= 0 && !ctl(id, IPC_STAT, &stat));
    int slot = id & IPC_ID_MASK;
    assert(ctl(slot, SHM_STAT, &stat) == id && ctl(slot, SHM_STAT_ANY, &stat) == id);
    parent->euid = 2000; parent->egid = parent->fsgid = 200;
    assert(get(0x5566, 0, 0400) == -LINUX_EACCES);
    assert(attach(id, 0, SHM_RDONLY) == -LINUX_EACCES);
    assert(ctl(id, IPC_STAT, &stat) == -LINUX_EACCES);
    assert(ctl(id, IPC_RMID, NULL) == -LINUX_EPERM);
    assert(ctl(id, IPC_SET, &stat) == -LINUX_EPERM);
    assert(ctl(slot, SHM_STAT_ANY, &stat) == id);
    struct task_groups *groups = malloc(sizeof(*groups) + sizeof(groups->ids[0]));
    assert(groups); groups->count = 1; groups->ids[0] = 100; parent->groups = groups;
    base = attach(id, 0, SHM_RDONLY);
    assert(base > 0 && !detach(base));
    assert(attach(id, 0, 0) == -LINUX_EACCES);
    parent->groups = NULL; free(groups);
    parent->cap_effective = 1ULL << CAP_IPC_OWNER;
    base = attach(id, 0, 0);
    assert(base > 0 && !detach(base) && !ctl(id, IPC_STAT, &stat));
    assert(ctl(id, IPC_RMID, NULL) == -LINUX_EPERM);
    parent->cap_effective = 1ULL << CAP_SYS_ADMIN;
    stat.shm_perm.mode = 0700;
    assert(!ctl(id, IPC_SET, &stat));
    parent->cap_effective = 0; parent->euid = 1000; parent->egid = parent->fsgid = 100;
    base = attach(id, 0, SHM_RDONLY | SHM_EXEC);
    assert(base > 0 && !address_space_user_page_writable(sched_task_as(parent), base));
    assert(!detach(base));
    base = attach(id, RELIEFNT_USER_BASE + 0x800001, SHM_RND);
    assert(base == RELIEFNT_USER_BASE + 0x800000);
    assert(attach(id, base, 0) == -LINUX_EINVAL);
    assert(!detach(base));
    assert(attach(id, 0, SHM_EXEC) == -LINUX_EACCES); /* Platform W^X. */
    assert(ctl(id, IPC_SET, (void *)1) == -LINUX_EFAULT);
    stat.shm_perm.uid = UINT32_MAX;
    assert(ctl(id, IPC_SET, &stat) == -LINUX_EINVAL);
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_perm.uid == 1000);
    parent->limits.memlock.rlim_cur = 4096;
    assert(ctl(id, SHM_LOCK, NULL) == -LINUX_ENOMEM);
    parent->euid = 2000;
    assert(ctl(id, SHM_LOCK, NULL) == -LINUX_EPERM);
    parent->cap_effective = 1ULL << CAP_IPC_LOCK;
    assert(!ctl(id, SHM_LOCK, NULL) && !ctl(id, SHM_UNLOCK, NULL));
    parent->euid = 1000; parent->cap_effective = 0;
    parent->limits.memlock.rlim_cur = 8192;
    assert(!ctl(id, SHM_LOCK, NULL));
    replacement = (int)get(IPC_PRIVATE, 4096, 0600);
    assert(ctl(replacement, SHM_LOCK, NULL) == -LINUX_ENOMEM);
    assert(!ctl(id, IPC_STAT, &stat) && (stat.shm_perm.mode & 02000));
    stat.shm_perm.mode = 0600;
    assert(!ctl(id, IPC_SET, &stat) && !ctl(id, IPC_STAT, &stat));
    assert(stat.shm_perm.mode & 02000);
    assert(!ctl(id, SHM_UNLOCK, NULL) && !ctl(replacement, SHM_LOCK, NULL));
    assert(!ctl(replacement, IPC_RMID, NULL) && !ctl(id, IPC_RMID, NULL));
    /* shmat creates a future mapping in this MM and obeys its lock allowance. */
    parent->limits.memlock.rlim_cur = 4096;
    assert(!syscall_mm_mlockall(LINUX_MCL_FUTURE | LINUX_MCL_ONFAULT));
    int locked_id = (int)get(IPC_PRIVATE, 8192, 0600);
    assert(locked_id >= 0);
    assert(attach(locked_id, 0, 0) == -LINUX_EAGAIN);
    parent->limits.memlock.rlim_cur = 8192;
    long locked_address = attach(locked_id, 0, 0);
    assert(locked_address > 0);
    struct task_vma *locked_vma = task_vma_containing(parent, locked_address, locked_address + 8192);
    assert(locked_vma && (locked_vma->flags & TASK_VMA_FLAG_LOCKED) &&
           (locked_vma->flags & TASK_VMA_FLAG_LOCKONFAULT));
    assert(!syscall_mm_munlockall());
    assert(!detach(locked_address) && !ctl(locked_id, IPC_RMID, NULL));
    assert(get(IPC_PRIVATE, 4096, 0600 | SHM_HUGETLB) == -LINUX_ENOSYS);
    id = (int)get(IPC_PRIVATE, 4096, 0600);
    assert(id >= 0 && !ctl(id, IPC_RMID, NULL));
    bool reused = false;
    for (unsigned i = 0; i < SYSV_SHM_SLOTS; ++i) {
        replacement = (int)get(IPC_PRIVATE, 4096, 0600);
        if ((replacement & IPC_ID_MASK) == (id & IPC_ID_MASK)) {
            assert(replacement != id);
            assert(ctl(id, IPC_STAT, &stat) == -LINUX_EINVAL);
            assert(attach(id, 0, 0) == -LINUX_EINVAL);
            reused = true;
        }
        assert(!ctl(replacement, IPC_RMID, NULL));
    }
    assert(reused && !initial_shared_memory.ids.count && !initial_shared_memory.pages && !shm_heap_live);
    id = (int)get(IPC_PRIVATE, 8192, 0600);
    crossing = RELIEFNT_USER_BASE + 16 * (2ULL * 1024ULL * 1024ULL) - 4096;
    before_tables = live_pages();
    shm_physical_budget = 1;
    assert(attach(id, crossing, 0) == -LINUX_ENOMEM);
    shm_physical_budget = -1;
    assert(live_pages() == before_tables);
    assert(!ctl(id, IPC_STAT, &stat) && !stat.shm_nattch);
    base = attach(id, crossing, 0);
    assert(base == (long)crossing);
    assert(address_space_clone_cow(sched_task_as(parent), sched_task_as(child)));
    struct task_vma *source = task_vma_containing(parent, base, base + 8192);
    child->vmas[0] = *source;
    child->vmas[0].sysv_shm_attachment = NULL;
    shm_fail_heap = 0;
    assert(sysv_shm_vma_clone(child, &child->vmas[0], source) == -LINUX_ENOMEM);
    shm_fail_heap = -1;
    assert(!child->vmas[0].sysv_shm_attachment);
    sched_task_vma_release(child); address_space_destroy(sched_task_as(child));
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    assert(!detach(base) && !ctl(id, IPC_RMID, NULL));
    id = (int)get(IPC_PRIVATE, 4096, 0600);
    base = attach(id, 0, 0);
    assert(base > 0 && !ctl(id, IPC_RMID, NULL));
    assert(syscall_handle_task_page_fault(parent, base, 6));
    /* Real CLONE_VM promotion retains the initial stack, even when a peer
     * receives a different supplied thread stack. */
    uint64_t stack_top = RELIEFNT_USER_TOP - 4096;
    uint64_t stack_low = stack_top - 2 * 4096;
    parent->stack_top = stack_top;
    parent->stack_low = stack_low;
    parent->limits.stack.rlim_cur = child->limits.stack.rlim_cur = LINUX_RLIM_INFINITY;
    parent->limits.as.rlim_cur = child->limits.as.rlim_cur = LINUX_RLIM_INFINITY;
    parent->limits.memlock.rlim_cur = child->limits.memlock.rlim_cur = 4096;
    assert(address_space_map_user_stack_page(sched_task_as(parent), stack_low));
    assert(address_space_map_user_stack_page(sched_task_as(parent), stack_top - 4096));
    uint64_t stack_phys = address_space_user_page_phys(sched_task_as(parent), stack_low);
    *(uint8_t *)mm_phys_to_virt(stack_phys) = 0x69;
    assert(!syscall_mm_mlockall(LINUX_MCL_FUTURE | LINUX_MCL_ONFAULT));
    assert(!task_promote_shared(parent, CLONE_VM));
    child->shared_mm = parent->shared_mm;
    ++child->shared_mm->references;
    child->stack_low = RELIEFNT_USER_BASE + 0x100000;
    child->stack_top = child->stack_low + 4096;
    assert(!syscall_mm_madvise(stack_low, 4096, LINUX_MADV_DONTNEED));
    current_pid[0] = child->pid;
    assert(syscall_handle_task_page_fault(child, stack_low, 6));
    stack_phys = address_space_user_page_phys(sched_task_as(child), stack_low);
    assert(stack_phys && !*(uint8_t *)mm_phys_to_virt(stack_phys));
    assert(!mm_locked_bytes(child));
    assert(syscall_handle_task_page_fault(child, stack_low - 4096, 6));
    assert(mm_locked_bytes(child) == 4096);
    assert(!syscall_handle_task_page_fault(child, stack_low - 8192, 6));
    assert(!address_space_user_page_phys(sched_task_as(child), stack_low - 8192));
    assert(!syscall_mm_munlock(stack_low - 4096, 4096));
    assert(!syscall_mm_madvise(stack_low - 4096, 4096, LINUX_MADV_DONTNEED));
    assert(syscall_handle_task_page_fault(child, stack_low - 4096, 6));
    assert(!mm_locked_bytes(child));
    assert(child->stack_low == RELIEFNT_USER_BASE + 0x100000);
    current_pid[0] = parent->pid;
    assert(!syscall_mm_madvise(stack_top - 4096, 4096, LINUX_MADV_DONTNEED));
    assert(syscall_handle_task_page_fault(parent, stack_top - 4096, 6));
    assert(mm_lock_flags(sched_task_as(child)) == (LINUX_MCL_FUTURE | LINUX_MCL_ONFAULT));
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    exec_replacement = (struct address_space){0};
    assert(address_space_create(&exec_replacement));
    sched_exec_replace_mm(child, &exec_replacement);
    assert(!mm_lock_flags(sched_task_as(child)));
    assert(mm_lock_flags(sched_task_as(parent)) == (LINUX_MCL_FUTURE | LINUX_MCL_ONFAULT));
    assert(!ctl(id, IPC_STAT, &stat) && stat.shm_nattch == 1);
    assert(address_space_user_page_phys(sched_task_as(parent), base));
    address_space_destroy(sched_task_as(child));
    exec_replacement = (struct address_space){0};
    assert(address_space_create(&exec_replacement));
    sched_exec_replace_mm(parent, &exec_replacement);
    assert(!mm_lock_flags(sched_task_as(parent)));
    assert(ctl(id, IPC_STAT, &stat) == -LINUX_EINVAL && !shm_heap_live);
    address_space_destroy(sched_task_as(parent));
    assert(!live_pages());
    check_shm_namespace_permissions(parent);
    tasks = NULL; task_count = 0; current_pid[0] = 0;
    puts("PASS real SysV SHM registry/PTE/VMA: zero pages, independent MMs, fork sharing,");
    puts("readonly max_prot, split nattch, RMID live IDs, shmdt pieces, failure rollback and final page reclamation");
    return 0;
}
