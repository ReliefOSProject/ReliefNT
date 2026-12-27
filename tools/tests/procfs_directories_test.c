#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include "../../include/reliefnt/audio.h"
#include <reliefnt/lock.h>
#include <reliefnt/random.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/net_namespace.h>
int sound_service_card_snapshot(uint32_t index, uint32_t *out_id,
                        struct audio_card_identity *identity)
{ (void)index; (void)out_id; (void)identity; return -2; }
#include "../../fs/proc/procfs.c"

static unsigned proc_entropy_calls;
static bool proc_entropy_fails = true;
static uint8_t proc_entropy_next = 1;
struct kernel_spinlock scheduler_lock = KERNEL_SPINLOCK_INIT;
void kernel_poll_readiness_notify(void) {}

/** @brief Supply distinguishable samples for the real proc UUID handlers.
 * @param buffer Writable byte array. @param length Must be 16 bytes.
 * @return Zero on success or negative EIO for the injected failure.
 */
int kernel_random_fill(void *buffer, size_t length)
{
    static const uint8_t sample[] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                     0x35, 0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc};
    assert(length == sizeof(sample));
    ++proc_entropy_calls;
    if (proc_entropy_fails) return -EIO;
    memcpy(buffer, sample, length);
    ((uint8_t *)buffer)[0] = proc_entropy_next++;
    return 0;
}

/** @brief Model IRQ-safe spinlock acquisition in this single-threaded fixture.
 * @param lock Unheld lock. @param flags Saved IRQ-state output.
 */
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{
    assert(!lock->state);
    lock->state = 1;
    *flags = 0;
}

/** @brief Release a held fixture lock.
 * @param lock Held lock. @param flags Previously saved IRQ state.
 */
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{
    assert(lock->state == 1 && !flags);
    lock->state = 0;
}
#ifndef MEMORY_REPORTING_REAL_PRODUCERS
/* Other proc tests model the separately linked memory reporting provider. */
bool proc_memory_is_file(const char *name)
{ return name && (!strcmp(name,"/proc/meminfo") || !strcmp(name,"/proc/swaps") || !strcmp(name,"/proc/vmstat")); }
int proc_memory_open(const char *name, void **out)
{ if (!out || !proc_memory_is_file(name)) return -22; *out=(void *)name; return 0; }
int proc_memory_read(void *view, uint64_t offset, void *buffer, uint32_t capacity, uint32_t *read)
{
    if (!view || !read || (!buffer && capacity)) return -22;
    struct text_stream stream={.offset=offset,.buffer=buffer,.capacity=capacity};
    const char *name = view;
    if (!strcmp(name, "/proc/meminfo"))
        text_string(&stream, "MemTotal: 1024 kB\nMemFree: 512 kB\nCached: 16 kB\nShmem: 4 kB\n");
    else if (!strcmp(name, "/proc/vmstat"))
        text_string(&stream, "pgalloc_normal 10\npgfault 2\n");
    else
        text_string(&stream, "Filename\tType\tSize\tUsed\tPriority\n");
    *read=stream.written; return 0;
}
void proc_memory_close(void *view) { (void)view; }
int oom_proc_score_for_task(struct task *task) { (void)task; return 0; }
void sched_oom_policy_get(const struct task *task, int *adjustment, int *minimum)
{ (void)task; if (adjustment) *adjustment=0; if (minimum) *minimum=0; }
int oom_adj_set(struct task *task, int value, struct task *caller)
{ (void)task; (void)value; (void)caller; return -EACCES; }
#else
#include <reliefnt/page_cache.h>
#include "../../kernel/sched/internal.h"
void page_cache_report(struct page_cache_report *out) { *out=(struct page_cache_report){0}; }
void page_cache_note_write(uint64_t physical) { (void)physical; }
uint64_t mm_emergency_reserve_pages(void) { return 0; }
uint64_t mm_swap_count_existing(const struct address_space *as) { (void)as; return 0; }
bool kernel_execution_is_outermost(void) { return true; }
#endif
int pty_inode_permissions(const struct storage_node *node,struct reliefos_permissions *value,bool write)
{(void)node;(void)value;(void)write;abort();}

static struct task_pty_fd fixture_ptys[2];
#ifdef MEMORY_REPORTING_REAL_PRODUCERS
static struct sched_task_object current_object = {.task = {.pid = 42, .name = "test", .uid = 1000,
    .pty_fds = fixture_ptys, .pty_fd_count = 2, .pty_fd_capacity = 2}};
static struct sched_task_object foreign_object = {.task = {.pid = 43, .name = "foreign", .uid = 2000}};
#define current current_object.task
#define foreign foreign_object.task
#else
static struct task current = {.pid = 42, .name = "test", .uid = 1000,
    .pty_fds = fixture_ptys, .pty_fd_count = 2, .pty_fd_capacity = 2};
static struct task foreign = {.pid = 43, .name = "foreign", .uid = 2000};
#endif
static bool expose_foreign;
static struct task extra_tasks[100];
static uint32_t visible_tasks = 1;
struct task_pty_fd *task_pty_fd_for_fd(struct task *t, int fd)
{ for (unsigned i = 0; i < sched_task_pty_capacity(t); ++i)
    if (t->pty_fds[i].used && t->pty_fds[i].fd == fd) return &t->pty_fds[i];
  return NULL; }
uint32_t sched_task_pty_capacity(const struct task *t) { return t->pty_fd_count; }
struct task_pty_fd *sched_task_pty_at(struct task *t, uint32_t i)
{ return i < t->pty_fd_count ? &t->pty_fds[i] : NULL; }
uint32_t sched_task_file_capacity(const struct task *t) { (void)t; return SCHED_TASK_FILE_MAX; }
struct task_file *task_file_for_fd(struct task *t, int fd)
{ return fd>=3 && fd<3+SCHED_TASK_FILE_MAX && t->files[fd-3].used ?
    task_file_description(&t->files[fd-3]) : NULL; }
/** @brief Model the separately linked descriptor metadata provider.
 * @param t Descriptor owner. @param fd Live descriptor. @param live Must be true.
 * @param out Caller-owned metadata. @return Zero or EBADF for a closed alias.
 */
int linux_stat_from_fd(struct task *t,int fd,bool live,struct linux_stat_abi *out)
{
    assert(live);
    struct task_file *file=task_file_for_fd(t,fd);
    if(!file)return -RELIEFOS_EBADF;
    *out=(struct linux_stat_abi){.st_ino=file->node.first_cluster,.st_mode=0600};
    return 0;
}
uint32_t pty_vt_number(uint32_t id) { return id >= 1 && id <= 6 ? id : 0; }
uint64_t address_space_user_resident_kib(const struct address_space *as)
{
    return as == sched_task_as(&current) ? 12 : 0;
}
struct task *sched_current_task(void) { return &current; }
uint32_t sched_current_pid(void) { return current.pid; }
struct task *sched_task_at(uint32_t index)
{ return index < visible_tasks ? (index ? &extra_tasks[index - 1] : &current) : NULL; }
struct task *sched_find(uint32_t pid)
{
    if (pid == current.pid) return &current;
    if (expose_foreign && pid == foreign.pid) return &foreign;
    for (uint32_t i = 1; i < visible_tasks; ++i)
        if (extra_tasks[i - 1].pid == pid) return &extra_tasks[i - 1];
    return NULL;
}
uint32_t sched_snapshot(struct task_snapshot_info *out, uint32_t capacity, uint64_t *tick)
{
    if (tick) *tick = 123;
    if (!out || !capacity) return visible_tasks;
    uint32_t count = visible_tasks < capacity ? visible_tasks : capacity;
    for (uint32_t i = 0; i < count; ++i)
        out[i] = (struct task_snapshot_info){.pid = sched_task_at(i)->pid};
    return count;
}
uint64_t time_uptime_ms(void) { return 1234; }
static uint64_t fixture_total_kib = 1024;
uint64_t mm_total_memory_kib(void) { return fixture_total_kib; }
uint64_t time_ticks(void)
{
    return 123;
}
uint64_t mm_free_memory_kib(void) { return 512; }
#ifndef TEST_REAL_INVENTORY
uint32_t smp_cpu_count(void) { return 1; }
#endif
void sched_cpu_ticks(uint64_t *busy, uint64_t *idle) { *busy = 10; *idle = 20; }
void sched_cpu_ticks_per_cpu(uint64_t *busy, uint64_t *idle, uint32_t capacity)
{ if (capacity) sched_cpu_ticks(busy, idle); }
void sched_cpu_runtime_snapshot(uint64_t *busy, uint64_t *idle,
    uint32_t *pids, uint32_t *ready, uint32_t capacity)
{ (void)pids; (void)ready;
  for (uint32_t cpu = 0; cpu < capacity; ++cpu) {
    if (busy) busy[cpu] = 10;
    if (idle) idle[cpu] = 20;
  } }
uint64_t sched_task_cpu_ticks(const struct task *task, bool process)
{ (void)process; return task->cpu_ticks; }
/* Subsystem boundaries supply deterministic real-state snapshots; all proc,
 * namespace, access and streaming implementations are linked production units. */
void sched_task_cpu_times(const struct task *t, bool process, uint64_t *u, uint64_t *k)
{
    (void)process;
    *u = t->cpu_ticks;
    *k = 0;
}
static uint64_t fixture_cpu_user = 10;
void sched_cpu_times(uint64_t *u, uint64_t *k, uint64_t *idle, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        u[i] = fixture_cpu_user;
        k[i] = 0;
        idle[i] = 20;
    }
}
void sched_load_averages(uint64_t loads[3])
{
    loads[0] = 65536;
    loads[1] = 32768;
    loads[2] = 65535;
}
void sched_proc_snapshot(struct sched_proc_stats *out)
{
    *out = (struct sched_proc_stats){
        .created = 123, .switches = 456, .last_pid = 42, .tasks = visible_tasks, .running = 1};
}
uint64_t irq_proc_total(void)
{
    return 123;
}
void irq_proc_emit(struct text_stream *s)
{
    text_string(s, "           CPU0\n 32: 123 timer\n");
}
static uint64_t fixture_net_generation;
int net_proc_emit_ns(struct text_stream *s, const char *leaf, struct net_namespace *ns)
{
    (void)leaf;
    char text[128];
    snprintf(text, sizeof(text), "fixture network snapshot %llu %llu\n",
             (unsigned long long)(ns ? ns->nsfs_inode : 0),
             (unsigned long long)fixture_net_generation);
    text_string(s, text);
    return 0;
}
int net_proc_emit(struct text_stream *s, const char *leaf)
{
    (void)leaf;
    text_string(s, "fixture network snapshot\n");
    return 0;
}
int block_proc_emit(struct text_stream *s, bool statistics)
{
    (void)statistics;
    text_string(s, "fixture block snapshot\n");
    return 0;
}
void mm_proc_snapshot(struct mm_proc_stats *out)
{
    *out = (struct mm_proc_stats){10, 5, 2};
}
void page_cache_memory_kib(uint64_t *resident, uint64_t *reclaimable)
{
    *resident = 16;
    *reclaimable = 8;
}
uint64_t tmpfs_memory_kib(void)
{
    return 4;
}
uint64_t proc_open_file_count(void)
{
    return 2;
}
uint64_t proc_pipe_policy(unsigned index)
{
    return index == 0 ? 1048576 : index == 1 ? 16384 : 0;
}
int time_clock_get(int clock, struct linux_timespec *out)
{
    (void)clock;
    out->tv_sec = 100;
    out->tv_nsec = 0;
    return 0;
}
uint64_t time_realtime_snapshot(struct linux_timespec *value)
{
    time_clock_get(LINUX_CLOCK_REALTIME, value);
    return 0;
}
static struct fixture_pte {
    const struct address_space *as;
    uint64_t page, phys, flags;
} fixture_ptes[32];
static unsigned fixture_pte_count;
static uint64_t fixture_cached_phys;
bool address_space_user_page_next(const struct address_space *as, uint64_t start, uint64_t end,
                                  uint64_t *page, uint64_t *phys, uint64_t *flags)
{
    struct fixture_pte *selected = NULL;
    for (unsigned i = 0; i < fixture_pte_count; ++i) {
        struct fixture_pte *p = &fixture_ptes[i];
        if (p->as == as && p->page >= start && p->page < end &&
            (!selected || p->page < selected->page))
            selected = p;
    }
    if (!selected)
        return false;
    *page = selected->page;
    *phys = selected->phys;
    *flags = selected->flags;
    return true;
}
int page_cache_owns(uint64_t phys)
{
    return phys && phys == fixture_cached_phys;
}
struct task_file *task_descriptor_for_fd(struct task *t, int fd)
{
    return fd >= 3 && fd < 3 + SCHED_TASK_FILE_MAX && t->files[fd - 3].used ? &t->files[fd - 3]
                                                                            : NULL;
}
/* All release interfaces must use this record, including its suffix. */
static const struct reliefos_system_info fixture_system = {
    .kernel_name = "ReliefNT", .kernel_version = "9.8.7-0123",
    .build_time = "2026-09-11 01:02:03",
};
const struct reliefos_system_info *reliefnt_system_info(void) { return &fixture_system; }

const char *userland_boot_cmdline(void) { return ""; }
#ifndef TEST_REAL_INVENTORY
int cpu_inventory_read(uint64_t o,void *b,uint32_t n,uint32_t *r) { (void)o;(void)b;(void)n;*r=0;return 0; }
int sysfs_lookup(const char *p,struct storage_node *n) { (void)p;(void)n;return -2; }
int sysfs_read(const char *p,uint64_t o,void *b,uint32_t n,uint32_t *r) { (void)p;(void)o;(void)b;(void)n;*r=0;return -2; }
int sysfs_readlink(const char *p,char *b,uint32_t n) { (void)p;(void)b;(void)n;return -2; }
int sysfs_readdir(const char *p,uint64_t *o,struct reliefos_dir_entry *e) { (void)p;(void)o;(void)e;return -2; }
#endif
struct task_vma *sched_task_vma_at(struct task *t,uint32_t i) { return i<SCHED_TASK_VMA_MAX? &sched_task_mm(t)->vmas[i]:NULL; }
int pty_get_foreground_pgid(uint32_t p,uint32_t *g) { (void)p;*g=0;return -2; }
static char argument_pages[8192];
bool address_space_user_page_readable(const struct address_space *a,uint64_t v) { (void)a;return v>=0x400000 && v<0x402000; }
uint64_t address_space_user_page_phys(const struct address_space *a,uint64_t v) { (void)a;return (v&~4095ULL)-0x400000+0x1000; }
void *paging_kernel_direct_map(uint64_t p) { return p>=0x1000 && p<0x3000?argument_pages+p-0x1000:NULL; }

static int proc_allocation_budget=-1;
static unsigned proc_allocations;
void *kernel_malloc(uint64_t size)
{
    if(!proc_allocation_budget)return NULL;
    if(proc_allocation_budget>0)--proc_allocation_budget;
    void *memory=malloc(size);if(memory)++proc_allocations;return memory;
}
void kernel_free(void *memory)
{if(memory){assert(proc_allocations);--proc_allocations;}free(memory);}
static unsigned proc_path_pins;
static char proc_long_directory[256],proc_long_file[256];
static int proc_path_lookup(void *context,const struct storage_node *parent,
                             const char *name,struct storage_node *out)
{
    (void)context;
    if(parent->first_cluster==1 && (!strcmp(name,"procdir") || !strcmp(name,"else"))) {
        *out=(struct storage_node){.type=RELIEFOS_FS_TYPE_DIR,
            .first_cluster=!strcmp(name,"procdir") ? 2 : 3};return 0;
    }
    if((parent->first_cluster==1 && !strcmp(name,proc_long_directory)) ||
       (parent->first_cluster==4 && !strcmp(name,proc_long_file))) {
        *out=(struct storage_node){.type=parent->first_cluster==1 ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_FILE,
            .first_cluster=parent->first_cluster==1 ? 4 : 5};return 0;
    }
    return -RELIEFOS_ENOENT;
}
static int proc_path_retain(void *context,const struct storage_node *node,void **pin)
{ (void)context;(void)node;++proc_path_pins;*pin=&proc_path_pins;return 0; }
static void proc_path_release(void *context,const struct storage_node *node,void *pin)
{ (void)context;(void)node;assert(pin==&proc_path_pins && proc_path_pins);--proc_path_pins; }
static bool proc_path_same(void *context,const struct storage_node *a,const struct storage_node *b)
{ (void)context;return a->first_cluster==b->first_cluster; }
/** @brief Exercise stat-only proc magic links and ordinary suffix errors. */
static void test_proc_fd_metadata(void)
{
    struct vfs_mount *mount=NULL;
    struct vfs_namespace ns={0};
    struct vfs_path root={0};
    assert(!proc_create_vfs_mount(&mount));
    assert(!vfs_namespace_init(&ns,mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));
    struct task_file *file=&current.files[0];
    *file=(struct task_file){.used=1,.node={.first_cluster=93}};
    struct vfs_lookup_policy policy={.flags=VFS_LOOKUP_FOLLOW|VFS_LOOKUP_STAT};
    struct vfs_lookup_result found={0};
    assert(!vfs_path_resolve(&ns,&root,&root,"self/fd/3",&policy,&found));
    assert(found.has_stat && found.stat.st_ino==93 && found.stat.st_mode==0600);
    vfs_path_put(&found.path);
    assert(vfs_path_resolve(&ns,&root,&root,"self/fd/3/.",&policy,&found)==-RELIEFOS_ENOTDIR);
    assert(vfs_path_resolve(&ns,&root,&root,"self/fd/3/",&policy,&found)==-RELIEFOS_ENOTDIR);
    policy.flags=VFS_LOOKUP_STAT;
    assert(!vfs_path_resolve(&ns,&root,&root,"self/fd/3",&policy,&found));
    assert(!found.has_stat && vfs_path_node(&found.path)->type==RELIEFOS_FS_TYPE_SYMLINK);
    vfs_path_put(&found.path);
    *file=(struct task_file){0};
    policy.flags|=VFS_LOOKUP_FOLLOW;
    assert(vfs_path_resolve(&ns,&root,&root,"self/fd/3",&policy,&found)==-RELIEFOS_ENOENT);
    vfs_path_put(&root);
    vfs_namespace_destroy(&ns);
    puts("PASS proc anonymous FD metadata, nofollow, suffixes and close");
}
static void test_proc_fd_object_link(void)
{
    static const struct vfs_backend_ops ops={.lookup=proc_path_lookup,.retain=proc_path_retain,
        .release=proc_path_release,.same_node=proc_path_same};
    struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR,.first_cluster=1};
    struct storage_node node={.type=RELIEFOS_FS_TYPE_FILE,.first_cluster=17};
    struct vfs_mount *mount=NULL;assert(!vfs_mount_new(&ops,NULL,NULL,&root,&mount));
    struct task_file *file=&current.files[0];
    *file=(struct task_file){.used=1,.node=node};strcpy(file->path,"/memfd:display-only (deleted)");
    assert(!vfs_path_anonymous(mount,&node,&file->path_ref));vfs_mount_put(mount);
    memcpy(file->path,"/memfd:",7);memset(file->path+7,'z',249);
    memcpy(file->path+256," (deleted)",11);
    char diagnostic[268];memset(diagnostic,'#',sizeof(diagnostic));
    assert(proc_readlink("/proc/self/fd/3",diagnostic,sizeof(diagnostic))==266);
    assert(!memcmp(diagnostic,file->path,266) && diagnostic[266]=='#');
    struct vfs_path target={0};
    assert(!proc_fd_get_path(&current,3,&target));
    assert(vfs_path_equal(&file->path_ref,&target));
    char name[64];assert(vfs_path_backend_name(&target,name,sizeof(name))==-RELIEFOS_ENOENT);
    vfs_path_put(&file->path_ref);*file=(struct task_file){0};
    assert(vfs_path_node(&target)->first_cluster==17 && proc_path_pins==2);
    vfs_path_put(&target);assert(!proc_path_pins);
    assert(proc_fd_get_path(&current,3,&target)==-RELIEFOS_ENOENT && !target.mount);
    puts("PASS proc FD magic target owns the anonymous file object without replaying display names");
}
/** @brief Assert one mountinfo record with IDs from the retained attachments.
 * @param table NUL-terminated output from the proc mountinfo view.
 * @param mount Retained proc attachment. @param parent Retained actual parent.
 * @param point Expected mountpoint relative to the view's captured root.
 */
static void assert_proc_mount_row(const char *table,const struct vfs_path *mount,
                                  const struct vfs_path *parent,const char *point)
{
    char expected[128];
    snprintf(expected,sizeof(expected),"%" PRIu64 " %" PRIu64 " 0:201 / %s rw - proc proc rw\n",
             vfs_path_mount_id(mount),vfs_path_mount_id(parent),point);
    assert(strstr(table,expected));
}

/** @brief Open a foreign task's graph and read it after that task is reaped.
 * @param ns Reader's live graph with a proc attachment at /else.
 * @param root Reader's retained root.
 */
static void test_foreign_proc_mount_view(struct vfs_namespace *ns,const struct vfs_path *root)
{
    struct task_fs_paths *paths=&foreign.fs_paths;
    assert(!paths->ns && !expose_foreign);
    vfs_path_get(root,&paths->root);vfs_path_get(root,&paths->cwd);
    assert(!vfs_namespace_clone(ns,&paths->root,&paths->cwd,&paths->ns));
    struct vfs_path target_mount={0},target_root={0},view={0};
    vfs_path_get(&paths->root,&target_root);
    assert(!vfs_path_lookup(paths->ns,&target_root,&target_root,"/else",0,&target_mount));
    expose_foreign=true;
    char name[64],text[512];uint32_t got=0;
    snprintf(name,sizeof(name),"/else/%u/mountinfo",foreign.pid);
    assert(!vfs_path_lookup(ns,root,root,name,VFS_LOOKUP_FOLLOW,&view));
    struct vfs_open_file *opened=NULL;
    assert(!vfs_file_open(&view,0,&opened) && opened);
    vfs_path_put(&view);
    expose_foreign=false;sched_task_identity_detach(&foreign);
    vfs_path_put(&paths->root);vfs_path_put(&paths->cwd);
    vfs_namespace_put(paths->ns);*paths=(struct task_fs_paths){0};
    assert(sched_task_namespace(&current)==ns && !sched_find(foreign.pid));
    assert(!vfs_file_read(opened,0,text,sizeof(text)-1,&got));text[got]=0;
    assert_proc_mount_row(text,&target_mount,&target_root,"/else");
    vfs_file_close(opened);
    assert(!vfs_path_namespace(&target_root) && !vfs_path_namespace(&target_mount));
    vfs_path_put(&target_mount);vfs_path_put(&target_root);
    assert(vfs_reclaim_mounts(2)==2 && !vfs_reclaim_pending());
}

/** @brief Exercise captured mount view notifications across graph operations. */
static void test_proc_mount_notifications(struct vfs_namespace *ns,
                                          const struct vfs_path *root,
                                          const struct vfs_path *source,
                                          const struct vfs_path *destination,
                                          struct vfs_open_file *first,
                                          struct vfs_open_file *second)
{
    uint64_t initial=0, generation=0;
    short ready=0;
    assert(vfs_file_poll(first,POLLIN|POLLPRI,false,&initial,&ready));
    assert(ready==POLLIN);
    assert(vfs_file_poll(second,POLLPRI,true,&generation,&ready));
    assert(!ready && generation==initial);
    assert(vfs_mount_move(ns,root,destination)==-EBUSY);
    assert(vfs_file_poll(first,POLLPRI,true,&generation,&ready));
    assert(!ready && generation==initial);

    assert(!vfs_mount_bind(ns,source,destination));
    assert(vfs_file_poll(first,POLLPRI,false,&generation,&ready));
    assert(ready==(POLLPRI|POLLERR) && generation!=initial);
    assert(vfs_file_poll(first,POLLPRI,false,NULL,&ready));
    assert(ready==(POLLPRI|POLLERR));
    assert(vfs_file_poll(first,POLLPRI,true,NULL,&ready));
    assert(ready==(POLLPRI|POLLERR));
    /* Another descriptor for the same OFD observes the consumed state. */
    struct vfs_open_file *alias=first;
    assert(vfs_file_poll(alias,POLLPRI,true,NULL,&ready) && !ready);
    assert(vfs_file_poll(second,POLLPRI,true,NULL,&ready));
    assert(ready==(POLLPRI|POLLERR));

    struct vfs_path bound={0};
    assert(!vfs_path_lookup(ns,root,root,"/else",0,&bound));
    assert(!vfs_path_bind_remount(&bound,0));
    assert(vfs_file_poll(first,POLLPRI,true,NULL,&ready));
    assert(ready==(POLLPRI|POLLERR));
    assert(!vfs_path_remount(&bound,0));
    assert(vfs_file_poll(first,POLLPRI,true,NULL,&ready));
    assert(ready==(POLLPRI|POLLERR));
    assert(!vfs_mount_set_propagation(ns,&bound,MS_PRIVATE));
    assert(vfs_file_poll(first,POLLPRI,true,NULL,&ready));
    assert(ready==(POLLPRI|POLLERR));
    assert(vfs_path_remount(root,UINT64_MAX)==-EOPNOTSUPP);
    assert(vfs_file_poll(first,POLLPRI,true,NULL,&ready) && !ready);
    assert(!vfs_mount_unmount_lazy(ns,&bound));
    vfs_path_put(&bound);
    assert(vfs_reclaim_mounts(1)==1);
    assert(vfs_file_poll(first,POLLPRI,true,NULL,&ready));
    assert(ready==(POLLPRI|POLLERR));
    puts("PASS proc mount view: isolated OFD state, non-consuming probes, bind, remount, propagation, detach and failure");
}

static void test_proc_mount_objects(void)
{
    static const struct vfs_backend_ops ops={.lookup=proc_path_lookup,.retain=proc_path_retain,
        .release=proc_path_release,.same_node=proc_path_same};
    struct storage_node node={.type=RELIEFOS_FS_TYPE_DIR,.first_cluster=1};
    struct vfs_namespace ns={0};struct vfs_mount *base=NULL,*proc=NULL;
    assert(!vfs_mount_new(&ops,NULL,NULL,&node,&base));
    assert(!vfs_namespace_init(&ns,base));vfs_mount_put(base);
    struct vfs_path root={0},point={0},destination={0},mounted={0},version={0};
    assert(!vfs_namespace_root(&ns,&root));
    assert(!vfs_path_lookup(&ns,&root,&root,"procdir",0,&point));
    assert(!vfs_path_lookup(&ns,&root,&root,"else",0,&destination));
    assert(!proc_create_vfs_mount(&proc));
    assert(!vfs_mount_attach(&ns,proc,&point));vfs_mount_put(proc);
    assert(!vfs_path_lookup(&ns,&root,&root,"/procdir",0,&mounted));
    assert(!vfs_path_lookup(&ns,&root,&root,"/procdir/sys/kernel/osrelease",VFS_LOOKUP_FOLLOW,&version));
    char bytes[64];uint32_t got=0;
    assert(!vfs_path_read(&version,0,bytes,sizeof(bytes),&got) && got==11 && !memcmp(bytes,"9.8.7-0123\n",11));
    struct reliefos_permissions mode;
    assert(!vfs_path_permissions(&version,&mode,false) && mode.mode==0444 && !mode.uid && !mode.gid);
    assert(vfs_path_permissions(&version,&mode,true)==-RELIEFOS_EROFS);
    struct task_file *file=&current.files[0];
    *file=(struct task_file){.used=1,.node={.type=RELIEFOS_FS_TYPE_FILE,.first_cluster=17}};
    strcpy(file->path,"/memfd:held (deleted)");
    assert(!vfs_path_anonymous(root.mount,&file->node,&file->path_ref));
    current.fs_paths.ns=vfs_namespace_get(&ns);
    vfs_path_get(&root,&current.fs_paths.root);vfs_path_get(&destination,&current.fs_paths.cwd);
    struct vfs_path mounts_view={0};char mount_text[512];
    assert(!vfs_path_lookup(&ns,&root,&root,"/procdir/self/mountinfo",VFS_LOOKUP_FOLLOW,&mounts_view));
    assert(!vfs_path_read(&mounts_view,0,mount_text,sizeof(mount_text)-1,&got));mount_text[got]=0;
    assert_proc_mount_row(mount_text,&mounted,&root,"/procdir");
    struct vfs_open_file *old_view=NULL,*new_view=NULL;
    unsigned open_baseline=proc_allocations;
    for(int budget=0;budget<3;++budget) {
        struct vfs_open_file *attempt=NULL;proc_allocation_budget=budget;
        int rc=vfs_file_open(&mounts_view,0,&attempt);proc_allocation_budget=-1;
        if(budget<2)assert(rc==-ENOMEM && !attempt);
        else {assert(!rc && attempt);vfs_file_close(attempt);}
        assert(proc_allocations==open_baseline);
    }
    assert(!vfs_file_open(&mounts_view,0,&old_view) && old_view);
    vfs_path_put(&current.fs_paths.root);vfs_path_get(&destination,&current.fs_paths.root);
    assert(!vfs_file_open(&mounts_view,0,&new_view) && new_view);
    assert(!vfs_file_read(old_view,0,mount_text,sizeof(mount_text)-1,&got));mount_text[got]=0;
    assert(strstr(mount_text,"/procdir rw - proc proc rw\n"));
    assert(!vfs_file_read(new_view,0,mount_text,sizeof(mount_text)-1,&got) && !got);
    vfs_path_put(&current.fs_paths.root);vfs_path_get(&root,&current.fs_paths.root);
    test_proc_mount_notifications(&ns,&root,&mounted,&destination,old_view,new_view);
    assert(!vfs_file_read(new_view,0,mount_text,sizeof(mount_text)-1,&got) && !got);
    vfs_path_get(&version,&sched_task_mm(&current)->executable_path);
    memset(proc_long_directory,'a',255);memset(proc_long_file,'b',255);
    char long_name[600],long_text[600];
    snprintf(long_name,sizeof(long_name),"/%s/%s",proc_long_directory,proc_long_file);
    struct vfs_path long_object={0};
    assert(!vfs_path_lookup(&ns,&root,&root,long_name,VFS_LOOKUP_FOLLOW,&long_object));
    struct task_file *long_fd=&current.files[1];*long_fd=(struct task_file){.used=1,.node=*vfs_path_node(&long_object)};
    strcpy(long_fd->path,"/deliberately-stale");vfs_path_get(&long_object,&long_fd->path_ref);
    assert(proc_readlink("/proc/self/fd/4",long_text,sizeof(long_text))==(int)strlen(long_name) &&
        !memcmp(long_text,long_name,strlen(long_name)));
    uint64_t fd_cursor=4;struct reliefos_dir_entry fd_entry;
    assert(proc_readdir("/proc/self/fd",&fd_cursor,&fd_entry)==1 && !strcmp(fd_entry.name,"4"));
    vfs_path_put(&long_object);vfs_path_put(&long_fd->path_ref);long_fd->path[0]=0;
    fd_cursor=4;
    assert(proc_readdir("/proc/self/fd",&fd_cursor,&fd_entry)==1 && !strcmp(fd_entry.name,"4"));
    *long_fd=(struct task_file){0};
    assert(proc_readlink("/proc/self/cwd",bytes,sizeof(bytes))==5 && !memcmp(bytes,"/else",5));
    struct vfs_path target={0},old_process={0},old_status={0};
    assert(!vfs_path_lookup(&ns,&root,&root,"/procdir/self/fd/3",VFS_LOOKUP_FOLLOW,&target));
    assert(vfs_path_equal(&target,&file->path_ref));vfs_path_put(&target);
    assert(!vfs_path_lookup(&ns,&root,&root,"/procdir/self/root",VFS_LOOKUP_FOLLOW,&target));
    assert(vfs_path_equal(&target,&root));vfs_path_put(&target);
    assert(!vfs_path_lookup(&ns,&root,&root,"/procdir/self/cwd",VFS_LOOKUP_FOLLOW,&target));
    assert(vfs_path_equal(&target,&destination));vfs_path_put(&target);
    assert(!vfs_path_lookup(&ns,&root,&root,"/procdir/42",VFS_LOOKUP_FOLLOW,&old_process));
    assert(!vfs_path_lookup(&ns,&root,&old_process,"status",VFS_LOOKUP_FOLLOW,&old_status));
    assert(!vfs_mount_move(&ns,&mounted,&destination));
    test_foreign_proc_mount_view(&ns,&root);
    assert(!vfs_path_read(&mounts_view,0,mount_text,sizeof(mount_text)-1,&got));mount_text[got]=0;
    assert_proc_mount_row(mount_text,&mounted,&root,"/else");assert(!strstr(mount_text,"/procdir"));
    assert(!vfs_file_read(old_view,0,mount_text,sizeof(mount_text)-1,&got));mount_text[got]=0;
    assert(strstr(mount_text,"/else rw - proc proc rw\n") && !strstr(mount_text,"/procdir"));
    assert(!vfs_file_read(new_view,0,mount_text,sizeof(mount_text)-1,&got));mount_text[got]=0;
    assert_proc_mount_row(mount_text,&mounted,&root,"/");
    vfs_path_put(&mounts_view);
    const char *actual_executable="/else/sys/kernel/osrelease";
    assert(proc_readlink("/proc/self/exe",bytes,sizeof(bytes))==(int)strlen(actual_executable) &&
        !memcmp(bytes,actual_executable,strlen(actual_executable)));
    assert(!vfs_path_lookup(&ns,&root,&root,"/else/self/exe",VFS_LOOKUP_FOLLOW,&target));
    assert(vfs_path_same_inode(&target,&version));vfs_path_put(&target);
    assert(!vfs_path_read(&version,0,bytes,sizeof(bytes),&got) && got==11 && !memcmp(bytes,"9.8.7-0123\n",11));
    assert(!vfs_path_lookup(&ns,&root,&root,"/else/self/fd/3",VFS_LOOKUP_FOLLOW,&target));
    assert(vfs_path_equal(&target,&file->path_ref));vfs_path_put(&target);
    uint64_t cursor=0;struct reliefos_dir_entry entry;
    bool found_self=false;int next;
    while((next=vfs_path_readdir(&mounted,&cursor,&entry))>0)
        if(!strcmp(entry.name,"self"))found_self=true;
    assert(!next && found_self);
    sched_task_identity_detach(&current); /* Simulate reap/reuse with the same PID and task address. */
    assert(vfs_path_lookup(&ns,&root,&old_process,"status",0,&target)==-RELIEFOS_ENOENT);
    assert(vfs_path_read(&old_status,0,bytes,sizeof(bytes),&got)==-RELIEFOS_ENOENT && !got);
    assert(!vfs_file_read(old_view,0,mount_text,sizeof(mount_text)-1,&got));mount_text[got]=0;
    assert(strstr(mount_text,"/else rw - proc proc rw\n"));
    assert(!vfs_file_read(new_view,0,mount_text,sizeof(mount_text)-1,&got));mount_text[got]=0;
    assert_proc_mount_row(mount_text,&mounted,&root,"/");
    vfs_file_close(old_view);vfs_file_close(new_view);
    assert(!vfs_path_lookup(&ns,&root,&root,"/else/42",0,&target));
    assert(!vfs_path_equal(&old_process,&target));vfs_path_put(&target);
    vfs_path_put(&old_status);vfs_path_put(&old_process);vfs_path_put(&version);
    vfs_path_put(&file->path_ref);*file=(struct task_file){0};
    vfs_path_put(&sched_task_mm(&current)->executable_path);
    vfs_path_put(&current.fs_paths.root);vfs_path_put(&current.fs_paths.cwd);
    vfs_namespace_put(current.fs_paths.ns);current.fs_paths.ns=NULL;
    vfs_path_put(&mounted);vfs_path_put(&destination);vfs_path_put(&point);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && !proc_path_pins);
    sched_task_identity_detach(&current);
    puts("PASS real proc mount: moved attachments, magic links and target graph retained across PID exit");
}
/** @brief Exercise per-instance process visibility through retained VFS paths. */
static void test_proc_mount_hidepid(void)
{
    struct vfs_mount *first = NULL, *second = NULL, *created = NULL, *clone = NULL;
    struct vfs_namespace first_ns = {0}, second_ns = {0}, created_ns = {0}, clone_ns = {0};
    struct vfs_path first_root = {0}, second_root = {0}, created_root = {0}, clone_root = {0};
    struct vfs_path held = {0}, held_file = {0}, held_link = {0}, found = {0};
    struct vfs_open_file *opened = NULL, *denied = NULL;
    struct linux_stat_abi status;
    struct reliefos_dir_entry entry;
    uint64_t cursor;
    uint32_t got;
    size_t link_length;
    char text[256];
    uint32_t old_fsuid = current.fsuid, old_fsgid = current.fsgid;
    uint64_t old_caps = current.cap_effective;

    current.fsuid = current.fsgid = 1000;
    current.cap_effective = 0;
    extra_tasks[0] = (struct task){.pid = 43, .name = "hidden",
        .uid = 2000, .euid = 2000, .suid = 2000, .fsuid = 2000,
        .gid = 2000, .egid = 2000, .sgid = 2000, .fsgid = 2000};
    visible_tasks = 2;

    assert(!proc_create_vfs_mount(&first) && !proc_create_vfs_mount(&second));
    assert(!vfs_namespace_init(&first_ns, first) && !vfs_namespace_init(&second_ns, second));
    vfs_mount_put(first);
    vfs_mount_put(second);
    assert(!vfs_namespace_root(&first_ns, &first_root));
    assert(!vfs_namespace_root(&second_ns, &second_root));
    assert(!vfs_path_lookup_child(&first_root, "43", &held));
    assert(!vfs_path_lookup_child(&held, "status", &held_file));
    assert(!vfs_path_lookup_child(&held, "cwd", &held_link));
    assert(!vfs_file_open(&held_file, 0, &opened) && opened);
    assert(!proc_create_vfs_mount_options("hidepid=2,gid=77", &created));
    assert(!vfs_namespace_init(&created_ns, created));
    vfs_mount_put(created);
    assert(!vfs_namespace_root(&created_ns, &created_root));
    assert(vfs_path_lookup_child(&created_root, "43", &found) == -ENOENT);
    assert(!vfs_mount_clone_root(&first_root, &clone));
    assert(!vfs_namespace_init(&clone_ns, clone));
    vfs_mount_put(clone);
    assert(!vfs_namespace_root(&clone_ns, &clone_root));

    assert(!vfs_path_remount_options(&first_root, 0, "hidepid=invisible,gid=77"));
    assert(vfs_path_lookup_child(&first_root, "43", &found) == -ENOENT);
    assert(!vfs_path_lookup_child(&second_root, "43", &found));
    vfs_path_put(&found);
    assert(vfs_path_stat(&held, &status) == -ENOENT);
    assert(vfs_path_stat(&held_file, &status) == -ENOENT);
    assert(vfs_path_lookup_child(&held, "status", &found) == -ENOENT);
    assert(vfs_path_lookup_child(&clone_root, "43", &found) == -ENOENT);
    assert(vfs_path_readlink(&held_link, text, sizeof(text), &link_length) == -ENOENT);
    assert(vfs_file_open(&held_file, 0, &denied) == -ENOENT && !denied);
    assert(!vfs_file_read(opened, 0, text, sizeof(text) - 1, &got));
    text[got] = 0;
    assert(strstr(text, "hidden"));
    cursor = 0;
    while (vfs_path_readdir(&first_root, &cursor, &entry) > 0)
        assert(strcmp(entry.name, "43"));
    cursor = 0;
    assert(vfs_path_readdir(&held, &cursor, &entry) == -ENOENT);

    current.fsgid = 77;
    assert(!vfs_path_lookup_child(&first_root, "43", &found));
    vfs_path_put(&found);
    assert(!vfs_path_lookup_child(&created_root, "43", &found));
    vfs_path_put(&found);
    assert(!vfs_path_stat(&held, &status));
    current.fsgid = 1000;
    const uint32_t groups[] = {77};
    assert(!task_groups_set(&current, groups, 1));
    assert(!vfs_path_stat(&held, &status));
    task_groups_release(&current);
    current.cap_effective = 1ULL << CAP_SYS_PTRACE;
    assert(!vfs_path_stat(&held, &status));
    current.cap_effective = 0;

    assert(vfs_path_remount_options(&first_root, MS_NOEXEC, "gid=88,hidepid=bad") == -EINVAL);
    assert(!(vfs_path_mount_flags(&first_root) & MS_NOEXEC));
    current.fsgid = 77;
    assert(!vfs_path_stat(&held, &status));
    current.fsgid = 1000;
    assert(!vfs_path_remount_options(&clone_root, 0, "gid=88"));
    assert(vfs_path_stat(&held, &status) == -ENOENT);
    current.fsgid = 88;
    assert(!vfs_path_stat(&held, &status));
    current.fsgid = 1000;
    assert(!vfs_path_remount_options(&first_root, 0, "hidepid=off"));
    assert(!vfs_path_stat(&held, &status));
    assert(!vfs_path_lookup_child(&clone_root, "43", &found));
    vfs_path_put(&found);

    extra_tasks[0].uid = extra_tasks[0].euid = extra_tasks[0].suid = 1000;
    extra_tasks[0].gid = extra_tasks[0].egid = extra_tasks[0].sgid = 1000;
    extra_tasks[1] = (struct task){.pid = 44, .tgid = 43, .name = "hidden-thread",
        .uid = 2000, .euid = 2000, .suid = 2000,
        .gid = 2000, .egid = 2000, .sgid = 2000};
    visible_tasks = 3;
    assert(!vfs_path_lookup_child(&created_root, "43", &found));
    struct vfs_path thread_dir = {0};
    assert(!vfs_path_lookup_child(&found, "task", &thread_dir));
    vfs_path_put(&found);
    cursor = 0;
    assert(vfs_path_readdir(&thread_dir, &cursor, &entry) == 1 && !strcmp(entry.name, "43"));
    assert(!vfs_path_readdir(&thread_dir, &cursor, &entry));
    assert(vfs_path_lookup_child(&thread_dir, "44", &found) == -ENOENT);
    current.fsgid = 77;
    assert(!vfs_path_lookup_child(&thread_dir, "44", &found));
    vfs_path_put(&found);
    vfs_path_put(&thread_dir);

    vfs_file_close(opened);
    vfs_path_put(&held_link);
    vfs_path_put(&held_file);
    vfs_path_put(&held);
    vfs_path_put(&first_root);
    vfs_path_put(&second_root);
    vfs_path_put(&created_root);
    vfs_path_put(&clone_root);
    assert(!vfs_namespace_destroy(&clone_ns) && !vfs_namespace_destroy(&created_ns));
    assert(!vfs_namespace_destroy(&first_ns) && !vfs_namespace_destroy(&second_ns));
    sched_task_identity_detach(&extra_tasks[0]);
    sched_task_identity_detach(&extra_tasks[1]);
    extra_tasks[0] = (struct task){0};
    extra_tasks[1] = (struct task){0};
    visible_tasks = 1;
    current.fsuid = old_fsuid;
    current.fsgid = old_fsgid;
    current.cap_effective = old_caps;
    puts("PASS proc hidepid: instance isolation, clones, threads, open views and remount rollback");
}

static void test_proc_mount_failures(void)
{
    unsigned before=proc_allocations,failed=0,passed=0;
    for(int budget=0;budget<7;++budget) {
        struct vfs_mount *mount=NULL;proc_allocation_budget=budget;
        int rc=proc_create_vfs_mount(&mount);proc_allocation_budget=-1;
        if(rc){assert(rc==-ENOMEM && !mount);++failed;}
        else {++passed;vfs_mount_put(mount);}
        assert(proc_allocations==before);
    }
    assert(failed && passed);
    struct task_identity *identity=NULL;
    assert(!sched_task_identity_get(&current,&identity));
    struct vfs_namespace ns={0};struct vfs_mount *mount=NULL;struct vfs_path root={0};
    assert(!proc_create_vfs_mount(&mount) && !vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));unsigned baseline=proc_allocations;
    failed=passed=0;
    for(int budget=0;budget<13;++budget) {
        struct vfs_path path={0};proc_allocation_budget=budget;
        int rc=vfs_path_lookup(&ns,&root,&root,"42/status",VFS_LOOKUP_FOLLOW,&path);
        proc_allocation_budget=-1;
        if(rc){assert(rc==-ENOMEM && !path.mount);++failed;}
        else {++passed;vfs_path_put(&path);}
        /* A borrowed lookup result may leave one bounded weak cache key,
         * while every failed held dentry/PID ownership must roll back. */
        assert(proc_allocations<=baseline+1);
    }
    assert(failed && passed);
    vfs_path_put(&root);assert(!vfs_namespace_destroy(&ns));
    sched_task_identity_put(identity);sched_task_identity_detach(&current);
    assert(proc_allocations==before);
    puts("PASS real proc mount allocation failures: context, inode keys, weak cache and PID references reclaimed");
}

/** @brief Exercise namespace links and persistent paths using the real proc provider. */
static void test_proc_mount_namespace_handles(void)
{
    unsigned before = proc_allocations;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0};
    struct vfs_mount *mount = NULL;
    assert(!proc_create_vfs_mount(&mount) && !vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    current.fs_paths.ns = vfs_namespace_get(&ns);
    expose_foreign = true;
    assert(!vfs_namespace_clone(&ns, NULL, NULL, &foreign.fs_paths.ns));
    struct vfs_namespace *old = foreign.fs_paths.ns;
    uint32_t old_euid = foreign.euid, old_egid = foreign.egid;
    foreign.euid = foreign.egid = 2000;
    uint64_t old_caps = current.cap_effective;
    current.cap_effective = 0;

    uint64_t cursor = 0;
    struct reliefos_dir_entry entry;
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "mnt"));
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "user"));
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "uts"));
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "net"));
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "pid"));
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "pid_for_children"));
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "ipc"));
    assert(proc_readdir("/proc/43/ns", &cursor, &entry) == 1);
    assert(entry.type == RELIEFOS_FS_TYPE_SYMLINK && !strcmp(entry.name, "cgroup"));
    assert(!proc_readdir("/proc/43/ns", &cursor, &entry));
    cursor = 0;
    bool listed = false;
    while (proc_readdir("/proc/43", &cursor, &entry) == 1)
        if (!strcmp(entry.name, "ns")) listed = entry.type == RELIEFOS_FS_TYPE_DIR;
    assert(listed);

    struct vfs_path dir = {0}, link = {0}, handle = {0}, fresh = {0};
    struct linux_stat_abi st;
    struct linux_statfs_abi fs;
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns", 0, &dir));
    assert(!vfs_path_stat(&dir, &st) && st.st_mode == (LINUX_S_IFDIR | 0511));
    assert(st.st_uid == 2000 && st.st_gid == 2000);
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/mnt", 0, &link));
    assert(!vfs_path_stat(&link, &st) && st.st_mode == (LINUX_S_IFLNK | 0777));
    assert(vfs_path_lookup(&ns, &root, &root, "43/ns/mnt", VFS_LOOKUP_FOLLOW, &handle) == -EACCES);
    char label[32] = {0}, expected[32];
    size_t length;
    assert(vfs_path_readlink(&link, label, sizeof(label), &length) == -EACCES);
    current.cap_effective = 1ULL << CAP_SYS_PTRACE;
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/mnt", VFS_LOOKUP_FOLLOW, &handle));
    assert(!vfs_path_stat(&handle, &st) && st.st_ino && st.st_mode == (LINUX_S_IFREG | 0444));
    assert(!vfs_path_statfs(&handle, &fs) && fs.f_type == 0x6e736673);
    uint64_t ino = st.st_ino, device = st.st_dev;
    snprintf(expected, sizeof(expected), "mnt:[%" PRIu64 "]", ino);
    proc_allocation_budget = 0;
    int count = proc_readlink("/proc/43/ns/mnt", label, sizeof(label));
    proc_allocation_budget = -1;
    assert(count == (int)strlen(expected) && !memcmp(label, expected, count));
    assert(proc_readlink("/proc/43/ns/mnt", label, 5) == 5 && !memcmp(label, "mnt:[", 5));
    assert(old->references == 2);

    /* A live proc link follows the current graph, unlike an already held handle. */
    foreign.fs_paths.ns = vfs_namespace_get(&ns);
    vfs_namespace_put(old);
    assert(old->references == 1);
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/mnt", VFS_LOOKUP_FOLLOW, &fresh));
    assert(!vfs_path_stat(&fresh, &st) && st.st_dev == device && st.st_ino != ino);
    uint64_t current_ino = st.st_ino;
    vfs_path_put(&fresh);
    for (unsigned i = 0; i < 3; ++i) {
        const char *const aliases[] = {"self/ns/mnt", "thread-self/ns/mnt", "42/task/42/ns/mnt"};
        assert(!vfs_path_lookup(&ns, &root, &root, aliases[i], VFS_LOOKUP_FOLLOW, &fresh));
        assert(!vfs_path_stat(&fresh, &st) && st.st_ino == current_ino);
        vfs_path_put(&fresh);
    }

    struct vfs_path user = {0}, initial_user = {0};
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/user", VFS_LOOKUP_FOLLOW, &initial_user));
    assert(!vfs_path_stat(&initial_user, &st) && st.st_dev == device && st.st_ino != current_ino);
    uint64_t initial_user_ino = st.st_ino;
    assert(!user_namespace_create(&current, &foreign.user_ns));
    struct user_namespace *scope = foreign.user_ns;
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/user", VFS_LOOKUP_FOLLOW, &user));
    assert(scope->references == 2);
    assert(!vfs_path_stat(&user, &st) && st.st_dev == device && st.st_ino != initial_user_ino);
    assert(st.st_mode == (LINUX_S_IFREG | 0444));
    uint64_t user_ino = st.st_ino;
    snprintf(label, sizeof(label), "user:[%" PRIu64 "]", user_ino);
    char user_label[64] = {0};
    count = proc_readlink("/proc/43/ns/user", user_label, sizeof(user_label));
    assert(count == (int)strlen(label) && !memcmp(user_label, label, count));
    const char *const user_aliases[] = {"self/ns/user", "thread-self/ns/user", "42/task/42/ns/user"};
    for (unsigned i = 0; i < 3; ++i) {
        assert(!vfs_path_lookup(&ns, &root, &root, user_aliases[i], VFS_LOOKUP_FOLLOW, &fresh));
        assert(!vfs_path_stat(&fresh, &st) && st.st_ino == initial_user_ino);
        vfs_path_put(&fresh);
    }
    foreign.user_ns = NULL;
    user_namespace_put(scope);
    assert(scope->references == 1);
    assert(!vfs_path_stat(&user, &st) && st.st_ino == user_ino);
    assert(!vfs_path_format_link(&ns, &root, &user, user_label, sizeof(user_label)));
    assert(!strcmp(user_label, label));
    vfs_path_put(&user);
    vfs_path_put(&initial_user);

    struct vfs_path uts = {0}, initial_uts = {0}, uts_link = {0};
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/uts", VFS_LOOKUP_FOLLOW, &initial_uts));
    assert(!vfs_path_stat(&initial_uts, &st) && st.st_dev == device && st.st_ino != initial_user_ino);
    uint64_t initial_uts_ino = st.st_ino;
    assert(!uts_namespace_create(NULL, NULL, &foreign.uts_ns));
    struct uts_namespace *uts_scope = foreign.uts_ns;
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/uts", 0, &uts_link));
    current.cap_effective = 0;
    assert(vfs_path_readlink(&uts_link, label, sizeof(label), &length) == -EACCES);
    assert(vfs_path_lookup(&ns, &root, &root, "43/ns/uts", VFS_LOOKUP_FOLLOW, &uts) == -EACCES);
    current.cap_effective = UINT64_C(1) << CAP_SYS_PTRACE;
    proc_allocation_budget = 0;
    assert(vfs_path_lookup(&ns, &root, &root, "43/ns/uts", VFS_LOOKUP_FOLLOW, &uts) == -ENOMEM);
    proc_allocation_budget = -1;
    assert(!uts.mount && uts_scope->references == 1);
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/uts", VFS_LOOKUP_FOLLOW, &uts));
    assert(nsfs_path_type(&uts) == CLONE_NEWUTS && uts_scope->references == 2);
    assert(!vfs_path_stat(&uts, &st) && st.st_mode == (LINUX_S_IFREG | 0444));
    uint64_t uts_ino = st.st_ino;
    assert(uts_ino != initial_uts_ino && uts_ino != user_ino && uts_ino != ino);
    snprintf(label, sizeof(label), "uts:[%" PRIu64 "]", uts_ino);
    char uts_label[64] = {0};
    count = proc_readlink("/proc/43/ns/uts", uts_label, sizeof(uts_label));
    assert(count == (int)strlen(label) && !memcmp(uts_label, label, count));
    const char *const uts_aliases[] = {"self/ns/uts", "thread-self/ns/uts", "42/task/42/ns/uts"};
    for (unsigned i = 0; i < 3; ++i) {
        assert(!vfs_path_lookup(&ns, &root, &root, uts_aliases[i], VFS_LOOKUP_FOLLOW, &fresh));
        assert(!vfs_path_stat(&fresh, &st) && st.st_ino == initial_uts_ino);
        vfs_path_put(&fresh);
    }
    struct vfs_path net = {0}, initial_net = {0}, net_link = {0};
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/net", VFS_LOOKUP_FOLLOW, &initial_net));
    struct net_namespace *borrowed_net = (void *)1;
    assert(nsfs_path_type(&initial_net) == CLONE_NEWNET);
    assert(nsfs_path_net_namespace(&initial_net, &borrowed_net) && !borrowed_net);
    assert(!vfs_path_stat(&initial_net, &st) && st.st_dev == device);
    uint64_t initial_net_ino = st.st_ino;
    assert(initial_net_ino != initial_uts_ino && initial_net_ino != initial_user_ino);
    assert(!net_namespace_create(NULL, &foreign.net_ns));
    struct net_namespace *net_scope = foreign.net_ns;
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/net", 0, &net_link));
    current.cap_effective = 0;
    char net_label[64] = {0}, net_expected[64];
    assert(vfs_path_readlink(&net_link, net_label, sizeof(net_label), &length) == -EACCES);
    assert(vfs_path_lookup(&ns, &root, &root, "43/ns/net", VFS_LOOKUP_FOLLOW, &net) == -EACCES);
    current.cap_effective = UINT64_C(1) << CAP_SYS_PTRACE;
    proc_allocation_budget = 0;
    assert(vfs_path_lookup(&ns, &root, &root, "43/ns/net", VFS_LOOKUP_FOLLOW, &net) == -ENOMEM);
    proc_allocation_budget = -1;
    assert(!net.mount && net_scope->references == 1);
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/net", VFS_LOOKUP_FOLLOW, &net));
    assert(nsfs_path_net_namespace(&net, &borrowed_net) && borrowed_net == net_scope);
    assert(net_scope->references == 2 && nsfs_path_type(&net) == CLONE_NEWNET);
    assert(!vfs_path_stat(&net, &st) && st.st_mode == (LINUX_S_IFREG | 0444));
    assert(!vfs_path_statfs(&net, &fs) && fs.f_type == 0x6e736673);
    uint64_t net_ino = st.st_ino;
    assert(net_ino != initial_net_ino && net_ino != uts_ino && net_ino != ino);
    snprintf(net_expected, sizeof(net_expected), "net:[%" PRIu64 "]", net_ino);
    proc_allocation_budget = 0;
    count = proc_readlink("/proc/43/ns/net", net_label, sizeof(net_label));
    proc_allocation_budget = -1;
    assert(count == (int)strlen(net_expected) && !memcmp(net_label, net_expected, count));
    assert(proc_readlink("/proc/43/ns/net", net_label, 5) == 5 && !memcmp(net_label, "net:[", 5));
    const char *const net_aliases[] = {"self/ns/net", "thread-self/ns/net", "42/task/42/ns/net"};
    for (unsigned i = 0; i < 3; ++i) {
        assert(!vfs_path_lookup(&ns, &root, &root, net_aliases[i], VFS_LOOKUP_FOLLOW, &fresh));
        assert(!vfs_path_stat(&fresh, &st) && st.st_ino == initial_net_ino);
        vfs_path_put(&fresh);
    }
    foreign.net_ns = NULL;
    net_namespace_put(net_scope);
    assert(net_scope->references == 1);
    foreign.uts_ns = NULL;
    uts_namespace_put(uts_scope);
    assert(uts_scope->references == 1);
    sched_task_identity_detach(&foreign); /* Retire the identity, reusing PID 43. */
    assert(vfs_path_readlink(&net_link, net_label, sizeof(net_label), &length) == -ENOENT);
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/net", VFS_LOOKUP_FOLLOW, &fresh));
    assert(!vfs_path_stat(&fresh, &st) && st.st_ino == initial_net_ino);
    vfs_path_put(&fresh);
    assert(!vfs_path_stat(&net, &st) && st.st_ino == net_ino);
    assert(!vfs_path_format_link(&ns, &root, &net, net_label, sizeof(net_label)));
    assert(!strcmp(net_label, net_expected));
    vfs_path_put(&net);
    vfs_path_put(&initial_net);
    vfs_path_put(&net_link);
    assert(vfs_path_readlink(&uts_link, uts_label, sizeof(uts_label), &length) == -ENOENT);
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/uts", VFS_LOOKUP_FOLLOW, &fresh));
    assert(!vfs_path_stat(&fresh, &st) && st.st_ino == initial_uts_ino);
    vfs_path_put(&fresh);
    assert(!vfs_path_stat(&uts, &st) && st.st_ino == uts_ino);
    assert(!vfs_path_format_link(&ns, &root, &uts, uts_label, sizeof(uts_label)));
    assert(!strcmp(uts_label, label));
    vfs_path_put(&uts);
    vfs_path_put(&initial_uts);
    vfs_path_put(&uts_link);
    assert(vfs_path_readlink(&link, label, sizeof(label), &length) == -ENOENT);
    assert(!vfs_path_lookup(&ns, &root, &root, "43/ns/mnt", VFS_LOOKUP_FOLLOW, &fresh));
    assert(!vfs_path_stat(&fresh, &st) && st.st_ino == current_ino);
    vfs_path_put(&fresh);
    assert(!vfs_path_stat(&handle, &st) && st.st_ino == ino);
    assert(!vfs_path_format_link(&ns, &root, &handle, label, sizeof(label)) && !strcmp(label, expected));
    vfs_path_put(&handle);
    vfs_path_put(&link);
    vfs_path_put(&dir);
    vfs_namespace_put(foreign.fs_paths.ns); foreign.fs_paths.ns = NULL;
    vfs_namespace_put(current.fs_paths.ns); current.fs_paths.ns = NULL;
    foreign.euid = old_euid; foreign.egid = old_egid;
    current.cap_effective = old_caps;
    expose_foreign = false;
    sched_task_identity_detach(&current);
    sched_task_identity_detach(&foreign);
    vfs_path_put(&root);
    /* The last handle retires the cloned graph; drain its backing mount pins. */
    assert(vfs_reclaim_pending());
    while (vfs_reclaim_mounts(8)) {}
    assert(!vfs_reclaim_pending());
    assert(!vfs_namespace_destroy(&ns));
    assert(proc_allocations == before);
    puts("PASS proc mount/user/UTS/net handles, aliases, permissions, OOM, stable identity and PID reuse");
}

/** @brief Exercise live UTS sysctl writes, scoped names and mount restrictions. */
static void test_proc_uts_controls(void)
{
    unsigned before = proc_allocations;
    uint32_t old_euid = current.euid, old_fsuid = current.fsuid;
    uint64_t old_caps = current.cap_effective;
    current.euid = current.fsuid = 0;
    current.cap_effective = UINT64_MAX;
    struct vfs_namespace ns = {0};
    struct vfs_mount *mount = NULL;
    struct vfs_path root = {0}, host = {0}, domain = {0};
    struct vfs_open_file *opened = NULL;
    assert(!proc_create_vfs_mount(&mount) && !vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, "sys/kernel/hostname", 0, &host));
    assert(!vfs_path_lookup(&ns, &root, &root, "sys/kernel/domainname", 0, &domain));
    struct linux_stat_abi st;
    assert(!vfs_path_stat(&host, &st) && st.st_mode == (LINUX_S_IFREG | 0644));
    assert(!st.st_uid && !st.st_gid);
    current.fsuid = 1000;
    current.cap_effective = 0;
    assert(!fs_permissions_check_path(&current, &host, FS_ACCESS_WRITE, false));
    assert(!fs_permissions_check_path(&current, &domain, FS_ACCESS_READ | FS_ACCESS_WRITE, false));
    assert(fs_permissions_check_path(&current, &host, FS_ACCESS_EXEC, false) == -EACCES);
    current.fsuid = 0;
    current.euid = 1000;
    current.cap_effective = UINT64_MAX;
    assert(fs_permissions_check_path(&current, &host, FS_ACCESS_WRITE, false) == -EACCES);
    assert(!fs_permissions_check_path(&current, &host, FS_ACCESS_READ, false));
    current.euid = 0;
    assert(!vfs_file_open(&host, LINUX_O_RDWR, &opened) && !opened);
    assert(!vfs_path_truncate(&host, 0));
    assert(vfs_path_truncate(&host, 1) == -EINVAL);
    uint32_t written, got;
    char text[80] = {0};
    assert(!vfs_path_write(&host, 0, "parent-host\nignored", 19, &written) && written == 19);
    assert(!vfs_path_read(&host, 0, text, sizeof(text), &got) && got == 12);
    assert(!memcmp(text, "parent-host\n", got));
    assert(!uts_namespace_create(NULL, NULL, &current.uts_ns));
    assert(!vfs_path_write(&host, 0, "child", 5, &written) && written == 5);
    assert(!vfs_path_write(&host, 5, "-host\n", 6, &written) && written == 6);
    assert(!vfs_path_read(&host, 0, text, sizeof(text), &got) && got == 11);
    assert(!memcmp(text, "child-host\n", got));
    assert(!vfs_path_write(&host, 20, "ignored", 7, &written) && written == 7);
    assert(!vfs_path_write(&domain, 0, "domain\0ignored", 14, &written) && written == 14);
    char hostname[65], domainname[65];
    linux_uts_names(hostname, domainname);
    assert(!strcmp(hostname, "child-host") && !strcmp(domainname, "domain"));
    memset(text, 'x', sizeof(text));
    assert(!vfs_path_write(&host, 0, text, sizeof(text), &written) && written == sizeof(text));
    linux_uts_names(hostname, domainname);
    assert(strlen(hostname) == 64 && hostname[63] == 'x');
    assert(!vfs_path_write(&host, 0, NULL, 0, &written) && !written);
    linux_uts_names(hostname, domainname);
    assert(strlen(hostname) == 64);
    assert(!vfs_path_write(&host, 0, "\n", 1, &written) && written == 1);
    linux_uts_names(hostname, domainname);
    assert(!hostname[0]);

    /* UTS sysctl DAC uses global effective root even inside a child scope. */
    current.euid = 1000;
    assert(vfs_path_write(&host, 0, "denied", 6, &written) == -EACCES && !written);
    assert(vfs_file_open(&host, LINUX_O_WRONLY, &opened) == -EACCES && !opened);
    current.euid = 0;
    assert(!vfs_path_bind_remount(&root, MS_RDONLY));
    assert(vfs_path_write(&host, 0, "readonly", 8, &written) == -EROFS && !written);
    assert(vfs_path_truncate(&host, 0) == -EROFS);
    assert(!vfs_path_bind_remount(&root, 0));
    uts_namespace_put(current.uts_ns);
    current.uts_ns = NULL;
    linux_uts_names(hostname, domainname);
    assert(!strcmp(hostname, "parent-host"));
    assert(!linux_uts_set("fixture-host", 12, 0));
    vfs_path_put(&host);
    vfs_path_put(&domain);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && proc_allocations == before);
    current.euid = old_euid;
    current.fsuid = old_fsuid;
    current.cap_effective = old_caps;
    puts("PASS live UTS sysctl scopes, string bounds, authorization and readonly views");
}

/** @brief Verify log controls and stream access on retained proc inodes. */
static void test_proc_printk_controls(void)
{
    unsigned before = proc_allocations;
    uint32_t old_euid = current.euid;
    uint64_t old_caps = current.cap_effective;
    struct vfs_namespace ns = {0};
    struct vfs_mount *mount = NULL;
    struct vfs_path root = {0}, kmsg = {0}, restrict_log = {0};
    struct vfs_open_file *file = NULL;
    assert(!proc_create_vfs_mount(&mount) && !vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    assert(!vfs_path_lookup(&ns, &root, &root, "kmsg", 0, &kmsg));
    assert(!vfs_path_lookup(&ns, &root, &root, "sys/kernel/dmesg_restrict", 0, &restrict_log));
    assert(vfs_path_node(&kmsg)->flags & STORAGE_NODE_FLAG_PROC_KMSG);
    current.euid = 0;
    current.cap_effective = 0;
    assert(vfs_file_open(&kmsg, LINUX_O_RDONLY, &file) == -EPERM && !file);
    current.cap_effective = 1ULL << CAP_SYSLOG;
    assert(!vfs_file_open(&kmsg, LINUX_O_RDONLY | LINUX_O_NONBLOCK, &file) && !file);
    uint32_t count;
    assert(vfs_path_write(&restrict_log, 0, "0\n", 2, &count) == -EPERM);
    current.cap_effective |= 1ULL << CAP_SYS_ADMIN;
    assert(!vfs_path_write(&restrict_log, 0, "0\n", 2, &count) && count == 2);
    char data[8];
    assert(!vfs_path_read(&restrict_log, 0, data, sizeof(data), &count) && count == 2);
    assert(!memcmp(data, "0\n", 2));
    assert(!vfs_path_write(&restrict_log, 0, "1\n", 2, &count) && count == 2);
    vfs_path_put(&restrict_log);
    vfs_path_put(&kmsg);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && proc_allocations == before);
    current.euid = old_euid;
    current.cap_effective = old_caps;
}

/** @brief Verify stable boot identity, fresh UUIDs and entropy retry via proc mounts. */
static void test_proc_random_uuid(void)
{
    struct vfs_namespace ns[2] = {0};
    struct vfs_path root[2] = {0}, boot_id[2] = {0};
    unsigned before = proc_allocations;
    for (unsigned i = 0; i < 2; ++i) {
        struct vfs_mount *mount = NULL;
        assert(!proc_create_vfs_mount(&mount));
        assert(!vfs_namespace_init(&ns[i], mount));
        vfs_mount_put(mount);
        assert(!vfs_namespace_root(&ns[i], &root[i]));
        assert(!vfs_path_lookup(&ns[i], &root[i], &root[i], "sys/kernel/random/boot_id", 0,
                                &boot_id[i]));
    }

    struct vfs_path kernel = {0}, random = {0};
    assert(!vfs_path_lookup(&ns[0], &root[0], &root[0], "sys/kernel", 0, &kernel));
    assert(!vfs_path_lookup(&ns[0], &root[0], &kernel, "random", 0, &random));
    struct reliefos_dir_entry entry;
    bool found_random = false;
    uint64_t cursor = 0;
    int rc;
    while ((rc = vfs_path_readdir(&kernel, &cursor, &entry)) > 0)
        if (!strcmp(entry.name, "random"))
            found_random = entry.type == RELIEFOS_FS_TYPE_DIR;
    assert(!rc && found_random);
    cursor = 0;
    assert(vfs_path_readdir(&random, &cursor, &entry) == 1 &&
           !strcmp(entry.name, "boot_id") && entry.type == RELIEFOS_FS_TYPE_FILE);

    struct linux_stat_abi st;
    assert(!vfs_path_stat(&random, &st) && st.st_mode == (LINUX_S_IFDIR | 0555));
    assert(!vfs_path_stat(&boot_id[0], &st) && st.st_mode == (LINUX_S_IFREG | 0444) &&
           st.st_size == 0 && !st.st_uid && !st.st_gid);
    assert(vfs_path_truncate(&boot_id[0], 0) == -EROFS);
    const char expected[] = "01234567-89ab-4def-b510-32547698badc\n";
    char text[sizeof(expected)] = {0};
    uint32_t got = 0;
    assert(!vfs_path_read(&boot_id[0], sizeof(expected) - 1, text, sizeof(text), &got) && !got);
    assert(!proc_entropy_calls);
    assert(vfs_path_read(&boot_id[0], 0, text, sizeof(text), &got) == -EIO && !got && !text[0]);
    proc_entropy_fails = false;
    assert(!vfs_path_read(&boot_id[0], 0, text, 7, &got) && got == 7);
    assert(!vfs_path_read(&boot_id[0], 7, text + 7, sizeof(text) - 7, &got) &&
           got == sizeof(expected) - 1 - 7);
    assert(!memcmp(text, expected, sizeof(expected)));
    proc_entropy_fails = true;
    memset(text, 0, sizeof(text));
    assert(!vfs_path_read(&boot_id[1], 0, text, sizeof(text), &got) && got == sizeof(expected) - 1);
    assert(!memcmp(text, expected, sizeof(expected)) && proc_entropy_calls == 2);

    struct vfs_path uuid = {0};
    assert(!vfs_path_lookup(&ns[0], &root[0], &random, "uuid", 0, &uuid));
    assert(vfs_path_readdir(&random, &cursor, &entry) == 1 &&
           !strcmp(entry.name, "uuid") && entry.type == RELIEFOS_FS_TYPE_FILE);
    assert(!vfs_path_readdir(&random, &cursor, &entry));
    assert(!vfs_path_stat(&uuid, &st) && st.st_mode == (LINUX_S_IFREG | 0444) &&
           st.st_size == 0 && !st.st_uid && !st.st_gid);
    assert(vfs_path_truncate(&uuid, 0) == -EROFS);
    assert(!vfs_path_read(&uuid, 0, text, 0, &got) && !got);
    assert(!vfs_path_read(&uuid, sizeof(expected) - 1, text, sizeof(text), &got) && !got);
    assert(!memcmp(text, expected, sizeof(expected)) && proc_entropy_calls == 2);
    assert(vfs_path_read(&uuid, 0, text, sizeof(text), &got) == -EIO && !got);
    assert(!memcmp(text, expected, sizeof(expected)));
    proc_entropy_fails = false;
    assert(!vfs_path_read(&uuid, 0, text, sizeof(text), &got) && got == 37 &&
           !memcmp(text, "02234567-89ab-4def-b510-32547698badc\n", 37));
    assert(!vfs_path_read(&uuid, 0, text, sizeof(text), &got) && got == 37 &&
           !memcmp(text, "03234567-89ab-4def-b510-32547698badc\n", 37));
    assert(!vfs_path_read(&uuid, 0, text, 2, &got) && got == 2 && !memcmp(text, "04", 2));
    assert(!vfs_path_read(&uuid, 1, text, sizeof(text), &got) && got == 36 &&
           !memcmp(text, "5234567-89ab-4def-b510-32547698badc\n", 36));
    assert(!vfs_path_read(&uuid, 36, text, sizeof(text), &got) && got == 1 && text[0] == '\n');
    assert(!vfs_path_read(&boot_id[0], 0, text, sizeof(text), &got) && got == 37 &&
           !memcmp(text, expected, sizeof(expected)));

    vfs_path_put(&uuid);
    vfs_path_put(&random);
    vfs_path_put(&kernel);
    for (unsigned i = 0; i < 2; ++i) {
        vfs_path_put(&boot_id[i]);
        vfs_path_put(&root[i]);
        assert(!vfs_namespace_destroy(&ns[i]));
    }
    assert(proc_allocations == before);
    puts("PASS proc random UUID reads, stable boot ID and entropy retry");
}

/** @brief Exercise namespace controls through captured production proc/VFS handles. */
static void test_proc_user_namespace_controls(void)
{
    unsigned before = proc_allocations;
    uint32_t old_euid = current.euid, old_egid = current.egid;
    uint32_t target_euid = foreign.euid, target_egid = foreign.egid;
    uint64_t old_caps = current.cap_effective;
    bool target_nondumpable = sched_task_mm(&foreign)->nondumpable;
    current.euid = current.egid = 1000;
    current.cap_effective = UINT64_MAX;
    foreign.euid = foreign.egid = 2000;
    sched_task_mm(&foreign)->nondumpable = false;
    expose_foreign = true;
    assert(!current.user_ns && !foreign.user_ns);
    assert(!user_namespace_create(&current, &foreign.user_ns));
    struct user_namespace *original = foreign.user_ns;

    struct vfs_mount *mount = NULL;
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, paths[3] = {0}, fresh = {0};
    struct vfs_open_file *opened[3] = {0}, *denied = NULL;
    assert(!proc_create_vfs_mount(&mount) && !vfs_namespace_init(&ns, mount));
    vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns, &root));
    const char *names[] = {"43/uid_map", "43/gid_map", "43/task/43/setgroups"};
    struct linux_stat_abi st;
    uint32_t got, written;
    char text[160] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        assert(!vfs_path_lookup(&ns, &root, &root, names[i], 0, &paths[i]));
        assert(!vfs_path_stat(&paths[i], &st));
        assert(st.st_mode == (LINUX_S_IFREG | (i == 2 ? 0600 : 0644)));
        assert(st.st_uid == 2000 && st.st_gid == 2000);
        assert(!vfs_path_truncate(&paths[i], 0));
        assert(vfs_path_truncate(&paths[i], 1) == -EINVAL);
        unsigned allocations = proc_allocations;
        uint32_t references = original->references;
        for (int budget = 0; budget < 2; ++budget) {
            proc_allocation_budget = budget;
            assert(vfs_file_open(&paths[i], LINUX_O_RDWR, &opened[i]) == -ENOMEM);
            proc_allocation_budget = -1;
            assert(!opened[i] && original->references == references);
            assert(proc_allocations == allocations);
        }
        assert(!vfs_file_open(&paths[i], LINUX_O_RDWR, &opened[i]) && opened[i]);
    }
    sched_task_mm(&foreign)->nondumpable = true;
    assert(!vfs_path_stat(&paths[0], &st) && !st.st_uid && !st.st_gid);
    sched_task_mm(&foreign)->nondumpable = false;
    assert(!vfs_file_read(opened[0], 0, text, sizeof(text), &got) && !got);
    assert(!vfs_file_read(opened[2], 0, text, sizeof(text), &got) && got == 6 &&
           !memcmp(text, "allow\n", 6));
    assert(vfs_path_write(&paths[0], 0, "0 1000 2\n", 9, &written) == -EROFS && !written);

    /* A descriptor opened without authority cannot borrow later privilege. */
    current.euid = 1001;
    current.cap_effective = 0;
    assert(vfs_file_open(&paths[2], LINUX_O_WRONLY, &denied) == -EACCES && !denied);
    assert(!vfs_file_open(&paths[0], LINUX_O_RDWR, &denied) && denied);
    current.cap_effective = UINT64_MAX;
    assert(vfs_file_write(denied, 0, "0 1000 2\n", 9, &written) == -EPERM && !written);
    vfs_file_close(denied);
    current.euid = 1000;
    current.cap_effective = 0;
    assert(vfs_file_write(opened[0], 0, "0 1000 2\n", 9, &written) == -EPERM && !written);

    /* Retire PID identity and replace its credentials before using old OFDs. */
    sched_task_identity_detach(&foreign);
    foreign.user_ns = NULL;
    user_namespace_put(original);
    assert(original->references == 3);
    assert(!user_namespace_create(&current, &foreign.user_ns));
    assert(vfs_file_open(&paths[0], LINUX_O_RDONLY, &denied) == -ENOENT && !denied);
    assert(!vfs_path_lookup(&ns, &root, &root, names[0], 0, &fresh));
    assert(!vfs_path_equal(&paths[0], &fresh));
    assert(!vfs_path_read(&fresh, 0, text, sizeof(text), &got) && !got);
    assert(!vfs_file_write(opened[2], 0, "deny\n", 5, &written) && written == 5);
    assert(!vfs_file_read(opened[2], 0, text, sizeof(text), &got) && got == 5 &&
           !memcmp(text, "deny\n", 5));
    assert(!vfs_path_sync_after_write(&paths[2], false));
    assert(!foreign.user_ns->setgroups_denied);
    current.cap_effective = UINT64_MAX;
    assert(!vfs_path_bind_remount(&root, MS_RDONLY));
    assert(vfs_file_write(opened[0], 0, "0 1000 2\n", 9, &written) == -EROFS && !written);
    assert(!vfs_path_bind_remount(&root, 0));
    assert(!vfs_file_write(opened[0], 0, "0 1000 2\n", 9, &written) && written == 9);
    assert(!vfs_file_write(opened[1], 0, "0 1000 2\n", 9, &written) && written == 9);
    assert(!vfs_path_sync_after_write(&paths[0], false));
    assert(user_namespace_id_to_kernel(original, false, 1) == 1001);
    assert(user_namespace_id_to_kernel(original, true, 1) == 1001);
    assert(user_namespace_id_to_kernel(foreign.user_ns, false, 0) == UINT32_MAX);
    assert(!vfs_file_read(opened[0], 0, text, sizeof(text), &got) && got == 33 &&
           !memcmp(text, "         0       1000          2\n", 33));
    assert(!vfs_file_read(opened[0], 11, text, 10, &got) && got == 10 &&
           !memcmp(text, "      1000", 10));
    assert(vfs_file_write(opened[0], 0, "5 1005 1\n", 9, &written) == -EPERM && !written);
    assert(vfs_file_write(opened[2], 0, "allow\n", 6, &written) == -EPERM && !written);

    for (unsigned i = 0; i < 3; ++i) {
        vfs_file_close(opened[i]);
        vfs_path_put(&paths[i]);
    }
    vfs_path_put(&fresh);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    user_namespace_put(foreign.user_ns);
    foreign.user_ns = NULL;
    sched_task_identity_detach(&foreign);
    foreign.euid = target_euid;
    foreign.egid = target_egid;
    sched_task_mm(&foreign)->nondumpable = target_nondumpable;
    expose_foreign = false;
    current.euid = old_euid;
    current.egid = old_egid;
    current.cap_effective = old_caps;
    assert(proc_allocations == before);
    puts("PASS proc user namespace controls: captures, permissions, PID reuse, readonly and OOM");
}

int main(void)
{
    test_proc_printk_controls();
    test_proc_uts_controls();
    assert(!linux_uts_set("fixture-host", 12, 0));
    test_proc_random_uuid();
    test_proc_fd_metadata();
    test_proc_fd_object_link();
    test_proc_mount_objects();
    test_proc_mount_failures();
    test_proc_mount_namespace_handles();
    test_proc_user_namespace_controls();
    test_proc_mount_hidepid();
    strcpy(current.path, "/usr/lib/reliefos/apps/procsys/procsys.elf");
    struct storage_node node;
    assert(proc_lookup("/proc/42", &node) == 0 && node.type == RELIEFOS_FS_TYPE_DIR);
    assert(proc_lookup("/proc/self", &node) == 0 && node.type == RELIEFOS_FS_TYPE_SYMLINK);
    struct task_identity *dynamic_identity = NULL;
    bool dynamic_magic = true;
    assert(!proc_mount_node_identity("/proc/self", &dynamic_identity, &dynamic_magic) &&
           !dynamic_identity && !dynamic_magic);
    assert(!proc_mount_node_identity("/proc/thread-self", &dynamic_identity, &dynamic_magic) &&
           !dynamic_identity && !dynamic_magic);
    assert(proc_lookup("/proc/43", &node) == -2);
    assert(proc_lookup("/proc/4294967338", &node) == -2);
    assert(proc_lookup("/proc/42unknown/stat", &node) == -2);
    assert(proc_lookup("/proc/42/stat", &node) == 0 && node.type == RELIEFOS_FS_TYPE_FILE);
    char contents[512];
    uint32_t got;
    assert(proc_read("/proc/sys/kernel/osrelease", 0, contents, sizeof(contents) - 1, &got) == 0);
    contents[got] = 0;
    assert(!strcmp(contents, "9.8.7-0123\n"));
    assert(proc_read("/proc/version", 0, contents, sizeof(contents) - 1, &got) == 0);
    contents[got] = 0;
    assert(!strcmp(contents, "ReliefNT version 9.8.7-0123 (2026-09-11 01:02:03)\n"));
    assert(proc_read("/proc/42/stat", 0, contents, sizeof(contents) - 1, &got) == 0 && got);
    contents[got] = 0;
    assert(strstr(contents, "42 (test)"));
    assert(proc_lookup("/proc/42/status", &node) == 0 && node.type == RELIEFOS_FS_TYPE_FILE);
    char link[64] = {0};
    assert(proc_readlink("/proc/self", link, sizeof(link)) == 2);
    assert(!memcmp(link, "42", 2));
    memset(link, 0, sizeof(link));
    /* A display filename alone is not an executed inode. The positive
     * owned-MM path case is exercised with the mounted graph below. */
    assert(proc_readlink("/proc/42/exe", link, sizeof(link)) == -RELIEFOS_ENOENT);
    assert(proc_readlink("/proc/42/stat", link, sizeof(link)) == -22);
    current.pty_fds[0] = (struct task_pty_fd){.used = 1, .fd = 0,
        .pty_id = 2, .endpoint = TASK_PTY_ENDPOINT_SLAVE};
    assert(proc_readlink("/proc/self/fd/0", link, sizeof(link)) == 9);
    assert(!memcmp(link, "/dev/tty2", 9));
    assert(proc_lookup("/proc/42/fd", &node) == 0 && node.type == RELIEFOS_FS_TYPE_DIR);
    assert(proc_lookup("/proc/42/fd/0", &node) == 0 && node.type == RELIEFOS_FS_TYPE_SYMLINK);
    assert(proc_readlink("/proc/self/fd/99", link, sizeof(link)) == -2);
    assert(proc_readlink("/proc/self/fd/4294967296", link, sizeof(link)) == -2);
    current.euid = current.suid = current.fsuid = 1001;
    current.as.cr3 = 4096;
    current.gid = 4000000000U; current.egid = current.sgid = current.fsgid = 4000000001U;
    assert(proc_read("/proc/42/status", 0, contents, sizeof(contents) - 1, &got) == 0 && got);
    contents[got] = 0;
    assert(strstr(contents, "Name:\ttest\n"));
    assert(strstr(contents, "Uid:\t1000\t1001\t1001\t1001\n"));
    assert(strstr(contents, "Gid:\t4000000000\t4000000001\t4000000001\t4000000001\n"));
    assert(strstr(contents, "VmRSS:\t12 kB\n"));
    sched_task_mm(&current)->env_start = 0x400ffc;
    sched_task_mm(&current)->env_end = 0x401008;
    memcpy(argument_pages + 4092, "VAR=a\0X=two\0", 12);
    assert(proc_lookup("/proc/self/environ", &node) == 0);
    assert(proc_read("/proc/self/environ", 0, contents, sizeof(contents), &got) == 0 && got == 12);
    assert(!memcmp(contents, "VAR=a\0X=two\0", 12));
    argument_pages[4096] = 'b';
    assert(proc_read("/proc/self/environ", 4, contents, 3, &got) == 0 && got == 3);
    assert(!memcmp(contents, "b\0X", 3));
    assert(proc_read("/proc/self/environ", 12, contents, sizeof(contents), &got) == 0 && got == 0);
    expose_foreign = true;
    foreign.uid=foreign.euid=foreign.suid=2000;
    strcpy(foreign.path,"/foreign-executable");
    uint32_t saved_euid=current.euid,saved_fsuid=current.fsuid;
    current.euid=current.fsuid=0; /* UID 0 without CAP_SYS_PTRACE is not a bypass. */
    assert(proc_readlink("/proc/43/exe",link,sizeof(link))==-RELIEFOS_EACCES);
    struct vfs_path denied={0};
    assert(proc_fd_get_path(&foreign,3,&denied)==-RELIEFOS_EACCES && !denied.mount);
    current.euid=saved_euid;current.fsuid=saved_fsuid;
    sched_task_mm(&foreign)->as.cr3 = 4096;
    sched_task_mm(&foreign)->env_start = sched_task_mm(&current)->env_start;
    sched_task_mm(&foreign)->env_end = sched_task_mm(&current)->env_end;
    assert(proc_read("/proc/43/environ", 0, contents, sizeof(contents), &got) == -RELIEFOS_EACCES && got == 0);
    foreign.uid = foreign.euid = foreign.suid = current.fsuid;
    foreign.gid = foreign.egid = foreign.sgid = current.fsgid;
    uint64_t foreign_cursor=0;struct reliefos_dir_entry foreign_entry;
    assert(proc_readdir("/proc/43/fd",&foreign_cursor,&foreign_entry)==0);
    assert(proc_read("/proc/43/environ", 0, contents, sizeof(contents), &got) == 0 && got == 12);
    sched_task_mm(&foreign)->nondumpable = true;
    assert(proc_readdir("/proc/43/fd",&foreign_cursor,&foreign_entry)==-RELIEFOS_EACCES);
    assert(proc_read("/proc/43/environ", 0, contents, sizeof(contents), &got) == -RELIEFOS_EACCES && got == 0);
    current.cap_effective |= 1ULL << CAP_SYS_PTRACE;
    assert(proc_read("/proc/43/environ", 0, contents, sizeof(contents), &got) == 0 && got == 12);
    current.cap_effective = 0;
    expose_foreign = false;
    uint64_t offset = 0;
    struct reliefos_dir_entry entry;
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "stat"));
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "cmdline"));
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "status"));
    const char *extra[] = {"mounts", "mountinfo", "exe", "cwd", "root"};
    for (unsigned i = 0; i < sizeof(extra) / sizeof(extra[0]); ++i) {
        assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, extra[i]));
        assert(entry.type == (i >= 2 ? RELIEFOS_FS_TYPE_SYMLINK : RELIEFOS_FS_TYPE_FILE));
    }
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "comm"));
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "environ"));
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "fd") && entry.type == RELIEFOS_FS_TYPE_DIR);
    const char *new_leaves[] = {"task",  "fdinfo",       "limits", "statm", "maps",
                                "smaps", "smaps_rollup", "auxv",   "io"};
    for (unsigned i = 0; i < sizeof(new_leaves) / sizeof(*new_leaves); ++i) {
        assert(proc_readdir("/proc/42", &offset, &entry) == 1 &&
               !strcmp(entry.name, new_leaves[i]));
        assert(entry.type == (i < 2 ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_FILE));
    }
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "oom_score") && entry.type == RELIEFOS_FS_TYPE_FILE);
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "oom_score_adj") && entry.type == RELIEFOS_FS_TYPE_FILE);
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "cgroup") && entry.type == RELIEFOS_FS_TYPE_FILE);
    assert(proc_readdir("/proc/42", &offset, &entry) == 1 && !strcmp(entry.name, "ns") && entry.type == RELIEFOS_FS_TYPE_DIR);
    const char *namespace_controls[] = {"uid_map", "gid_map", "setgroups"};
    for (unsigned i = 0; i < 3; ++i)
        assert(proc_readdir("/proc/42", &offset, &entry) == 1 &&
               !strcmp(entry.name, namespace_controls[i]) && entry.type == RELIEFOS_FS_TYPE_FILE);
    assert(proc_readdir("/proc/42", &offset, &entry) == 0);
    offset = 0;
    /* Anonymous descriptors must survive proc inode lookup during getdents.
     * GLib enumerates this directory to close inherited spawn pipe ends. */
    current.files[0] = (struct task_file){.used = 1, .flags = TASK_FILE_FLAG_PIPE, .aux = 77};
    assert(!proc_lookup("/proc/42/fd/3", &node) && node.type == RELIEFOS_FS_TYPE_SYMLINK);
    assert(proc_readdir("/proc/42/fd", &offset, &entry) == 1 && !strcmp(entry.name, "0"));
    assert(proc_readdir("/proc/42/fd", &offset, &entry) == 1 && !strcmp(entry.name, "3"));
    current.files[0] = (struct task_file){0};
    offset = 0;
    assert(proc_readdir("/proc/42/fd", &offset, &entry) == 1 && !strcmp(entry.name, "0"));
    assert(proc_readdir("/proc/42/fd", &offset, &entry) == 0);
    current.pty_fds[1] = (struct task_pty_fd){.used = 1, .fd = 2048,
        .pty_id = 2, .endpoint = TASK_PTY_ENDPOINT_SLAVE};
    assert(!proc_lookup("/proc/42/fd/2048", &node) && node.type == RELIEFOS_FS_TYPE_SYMLINK);
    assert(proc_readlink("/proc/self/fd/2048", link, sizeof(link)) == 9);
    offset = 1;
    assert(proc_readdir("/proc/42/fd", &offset, &entry) == 1 && !strcmp(entry.name, "2048"));
    assert(proc_readdir("/proc/42/fd", &offset, &entry) == 0);
    assert(proc_lookup("/proc/mounts", &node) == 0 && node.type == RELIEFOS_FS_TYPE_SYMLINK);
    memset(link, '#', sizeof(link));
    assert(proc_readlink("/proc/mounts", link, 4) == 4 && !memcmp(link, "self", 4) && link[4] == '#');
    strcpy(sched_task_cwd(&current), "/home/test");
    assert(proc_readlink("/proc/self/cwd", link, sizeof(link)) == -RELIEFOS_ENOENT);
    assert(proc_readlink("/proc/self/root", link, sizeof(link)) == -RELIEFOS_ENOENT);
    assert(proc_read("/proc/self/mountinfo", 0, contents, sizeof(contents), &got) == -RELIEFOS_ENOENT && !got);
    assert(proc_read("/proc/filesystems", 0, contents, sizeof(contents) - 1, &got) == 0);
    contents[got] = 0;
    /* tmpfs now has a real mount backend, also exercised by the FIFO VM probe.
     * ext4 is listed because the ext-family backend serves both revisions. */
    assert(strstr(contents, "\text2\n") && strstr(contents, "\text4\n") &&
           strstr(contents, "\ttmpfs\n"));
    assert(proc_read("/proc/sys/kernel/hostname", 0, contents, sizeof(contents) - 1, &got) == 0);
    contents[got] = 0;
    assert(!strcmp(contents, "fixture-host\n"));
    offset = 0;
    int found = 0;
    while (proc_readdir("/proc", &offset, &entry) > 0) {
        char path[256];
        snprintf(path, sizeof(path), "/proc/%s", entry.name);
        assert(proc_lookup(path, &node) == 0 && entry.type == node.type);
        if (!strcmp(entry.name, "42")) found = 1;
    }
    assert(found);
    /* Process cookies cannot be scheduler array indexes: reaping swaps the
     * last live entry into the removed slot between getdents calls. */
    visible_tasks=4;
    extra_tasks[0]=(struct task){.pid=100,.name="retiring"};
    extra_tasks[1]=(struct task){.pid=200,.name="stable"};
    extra_tasks[2]=(struct task){.pid=300,.name="moved"};
    offset=0;
    do { assert(proc_readdir("/proc",&offset,&entry)==1); } while(strcmp(entry.name,"42"));
    assert(proc_readdir("/proc",&offset,&entry)==1 && !strcmp(entry.name,"100"));
    extra_tasks[0]=extra_tasks[2];visible_tasks=3;
    assert(proc_readdir("/proc",&offset,&entry)==1 && !strcmp(entry.name,"200"));
    assert(proc_readdir("/proc",&offset,&entry)==1 && !strcmp(entry.name,"300"));
    assert(proc_readdir("/proc",&offset,&entry)==0);
    extra_tasks[0]=(struct task){.pid=UINT32_MAX,.name="last-pid"};visible_tasks=2;
    offset=0;
    do { assert(proc_readdir("/proc",&offset,&entry)==1); } while(strcmp(entry.name,"42"));
    assert(proc_readdir("/proc",&offset,&entry)==1 && !strcmp(entry.name,"4294967295"));
    assert(proc_readdir("/proc",&offset,&entry)==0);
    /* Both proc enumeration and Linux stat's thread count must see tasks
     * created after the scheduler's initial 64 slots. */
    visible_tasks = 101;
    for (uint32_t i = 0; i < 100; ++i)
        extra_tasks[i] = (struct task){.pid = 100 + i, .tgid = 42, .name = "thread"};
    offset = 0;
    unsigned numeric_entries = 0;
    while (proc_readdir("/proc", &offset, &entry) > 0)
        if (entry.name[0] >= '0' && entry.name[0] <= '9') ++numeric_entries;
    assert(numeric_entries == 1);
    offset = 0;
    numeric_entries = 0;
    while (proc_readdir("/proc/42/task", &offset, &entry) > 0)
        ++numeric_entries;
    assert(numeric_entries == 101);
    assert(proc_read("/proc/42/stat", 0, contents, sizeof(contents) - 1, &got) == 0);
    contents[got] = 0;
    char *field = strchr(contents, ')') + 2;
    for (unsigned n = 3; n < 20; ++n) field = strchr(field, ' ') + 1;
    assert(!strncmp(field, "101 ", 4));
    puts("PASS procfs task directory lookup, traversal, enumeration and overflow rejection");
    return 0;
}
