/* SPDX-License-Identifier: Apache-2.0 */
/* Existing whole VFS composition supplies the real tmpfs/inode adapters and
 * physical-I/O boundary stubs. Production code is independently compiled. */
#include <inttypes.h>

#define RELIEFNT_FIXTURE_REGISTER_TYPES
#define RELIEFNT_FIXTURE_OWN_IRQ_LOCKS
#define RELIEFNT_FIXTURE_ISO_READER
#define RELIEFNT_FIXTURE_SECTOR_STATS
#define RELIEFNT_FIXTURE_REAL_DAC
#define RELIEFNT_FIXTURE_REAL_PTY
#define RELIEFNT_FIXTURE_PTY_METADATA
#define RELIEFNT_FIXTURE_UNMAPPED_TRUNCATE
#define RELIEFNT_FIXTURE_SEPARATE_JOURNAL
#define RELIEFNT_FIXTURE_DEVICE_FLUSH
#define main storage_mkdir_reference_main
#define sched_current_task storage_fixture_current_task
#include "storage_mkdir_mount_test.c"
#undef sched_current_task
#undef main
static unsigned file_size_signals;
/** @brief Observe FSIZE delivery while keeping the VFS fixture alive.
 * @param task Calling actor. @param signal_number Expected SIGXFSZ.
 * @return Zero after counting the signal.
 */
int kernel_signal_queue_task(struct task *task,int signal_number)
{assert(task && signal_number==25);++file_size_signals;return 0;}
#include "../../fs/vfs/storage_backend.h"
#include <reliefnt/mount.h>
#include <reliefnt/block_map.h>
#include <reliefnt/exec_file.h>
#include <reliefnt/module.h>
#include <reliefnt/devfs.h>
#include <reliefnt/devpts.h>
#include <reliefnt/cgroup.h>
#include <reliefnt/deferred.h>
#include <reliefnt/fsnotify.h>
#include <reliefnt/fsnotify_vfs.h>
#include <reliefnt/nsfs.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/pty.h>
#include <reliefnt/pseudo_fs.h>
#include <reliefnt/console.h>
#include <reliefnt/permissions.h>
#include <reliefnt/procfs.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/inventory.h>
#include "../../kernel/syscall/internal.h"
#include "../../kernel/syscall/ipc/unix_path.h"
#include "../../kernel/exec/pending.h"
#include <reliefnt/kernel_file.h>
#include <linux/nsfs.h>
#include <linux/sched.h>
#include <linux/socket.h>
#include "../../fs/vfs/mount_internal.h"
#include "../../fs/operations.h"
#include "cluster_provider_trace.h"

static void runtime_block_mount_api(const uint8_t *bytes, uint32_t sectors, const char *type);

/** @brief Model the absent audio registry in this filesystem-only fixture.
 * @param token Unmodelled card identity.
 * @return ENODEV; no card discovery or audio I/O is part of this fixture.
 * Native ALSA numbers are exercised by the dedicated devfs/descriptor tests.
 */
int sound_service_card_index(uint32_t token)
{(void)token;return -19;}

/** @brief Provide a deterministic timestamp for the storage fixture. */
uint64_t time_uptime_us(void)
{return 0;}

static const struct storage_filesystem_ops *counted_provider;
static unsigned provider_roots,provider_lookups,provider_reads,provider_directories;
static unsigned provider_stats,provider_permissions,provider_times,provider_statfs;
static unsigned provider_holds,provider_puts,provider_writes,provider_truncates;
static unsigned provider_creates,provider_removes,provider_renames,provider_links;
static int counted_root(struct storage_volume *volume,struct storage_node *out)
{ ++provider_roots;return counted_provider->root(volume,out); }
static int counted_lookup(struct storage_volume *volume,const struct storage_node *parent,
                          const char *name,struct storage_node *out)
{ ++provider_lookups;return counted_provider->lookup(volume,parent,name,out); }
static int counted_read(struct storage_volume *volume,const struct storage_node *node,uint64_t offset,
                        void *bytes,uint32_t capacity,uint32_t *length,
                        struct storage_read_cursor *cursor,uint64_t flags)
{
    ++provider_reads;assert(flags&MS_NOATIME);
    return counted_provider->read(volume,node,offset,bytes,capacity,length,cursor,flags);
}
static int counted_readdir(struct storage_volume *volume,const struct storage_node *node,uint64_t *cursor,
                           struct reliefos_dir_entry *entry,uint64_t flags)
{
    ++provider_directories;assert(flags&MS_NOATIME);
    return counted_provider->readdir(volume,node,cursor,entry,flags);
}
static int counted_stat(struct storage_volume *volume,const struct storage_node *node,struct linux_stat_abi *out)
{ ++provider_stats;return counted_provider->stat(volume,node,out); }
static int counted_permissions(struct storage_volume *volume,const struct storage_node *node,
                               struct reliefos_permissions *value,bool write)
{ ++provider_permissions;return counted_provider->permissions(volume,node,value,write); }
static int counted_times(struct storage_volume *volume,const struct storage_node *node,
                         const struct linux_timespec *atime,const struct linux_timespec *mtime,bool update_ctime)
{ ++provider_times;return counted_provider->utimens(volume,node,atime,mtime,update_ctime); }
static int counted_statfs(struct storage_volume *volume,struct linux_statfs_abi *out)
{ ++provider_statfs;return counted_provider->statfs(volume,out); }
static int counted_hold(struct storage_volume *volume,const struct storage_node *node)
{ ++provider_holds;return counted_provider->hold_inode(volume,node); }
static int counted_put(struct storage_volume *volume,const struct storage_node *node,bool unlinked)
{ ++provider_puts;return counted_provider->put_inode(volume,node,unlinked); }
static int counted_write(struct storage_volume *volume,struct storage_node *node,uint64_t offset,
                         const void *bytes,uint32_t length,uint32_t *written)
{ ++provider_writes;return counted_provider->write(volume,node,offset,bytes,length,written); }
static int counted_truncate(struct storage_volume *volume,struct storage_node *node,uint64_t length)
{ ++provider_truncates;return counted_provider->truncate(volume,node,length); }
static int counted_create(struct storage_volume *volume,const struct storage_node *parent,const char *name,uint32_t mode,
                          const struct reliefos_permissions *value,const char *target,uint32_t umask,
                          struct storage_node *out)
{ ++provider_creates;return counted_provider->create(volume,parent,name,mode,value,target,umask,out); }
static int counted_remove(struct storage_volume *volume,const struct storage_node *parent,const char *name,
                          const struct storage_node *node,bool directory)
{ ++provider_removes;return counted_provider->remove(volume,parent,name,node,directory); }
static int counted_rename(struct storage_volume *volume,const struct storage_rename_args *args)
{ ++provider_renames;return counted_provider->rename(volume,args); }
static int counted_link(struct storage_volume *volume,const struct storage_node *source,
                        const struct storage_node *parent,const char *name)
{ ++provider_links;return counted_provider->link(volume,source,parent,name); }
static void real_instance_dispatch(struct storage_volume *volume)
{
    counted_provider=volume->fs_ops;assert(counted_provider);
    struct storage_filesystem_ops traced=*counted_provider;
    traced.root=counted_root;traced.lookup=counted_lookup;
    traced.read=counted_read;traced.readdir=counted_readdir;volume->fs_ops=&traced;
    traced.stat=counted_stat;traced.permissions=counted_permissions;
    traced.utimens=counted_times;traced.statfs=counted_statfs;
    traced.hold_inode=counted_hold;traced.put_inode=counted_put;
    traced.write=counted_write;traced.truncate=counted_truncate;
    traced.create=counted_create;traced.remove=counted_remove;traced.rename=counted_rename;traced.link=counted_link;
    struct vfs_mount *mount=NULL;struct vfs_namespace ns={0};struct vfs_path root={0},found={0};
    assert(!storage_create_vfs_mount(volume,NULL,&mount));
    assert(!vfs_mount_set_flags(mount,MS_NOATIME));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));
    assert(vfs_path_lookup_child(&root,"provider-missing",&found)==-ENOENT);
    assert(!vfs_path_create_node(&root,"provider-file",LINUX_S_IFREG,
        &(struct reliefos_permissions){0600,0,0},NULL,&found));
    uint32_t done=0;assert(!vfs_path_write(&found,0,"native",6,&done) && done==6);
    char content[16]={0};
    assert(!vfs_path_read(&found,0,content,sizeof(content),&done) && done==6 && !memcmp(content,"native",6));
    struct storage_read_cursor read_cursor={0};
    assert(!vfs_path_read_cursor(&found,1,content,2,&done,&read_cursor) && done==2 && !memcmp(content,"at",2));
    uint64_t cursor=0;struct reliefos_dir_entry entry;
    assert(vfs_path_readdir(&root,&cursor,&entry)==1);
    assert(provider_reads==2 && provider_directories==1);
    struct reliefos_permissions mode={0640,0,0};
    assert(!vfs_path_permissions(&found,&mode,true));
    assert(!vfs_path_utimens(&found,&(struct linux_timespec){123,0},&(struct linux_timespec){456,0}));
    struct linux_stat_abi status;
    assert(!vfs_path_stat(&found,&status) && status.st_size==6 && (status.st_mode&07777)==0640);
    assert(status.atime_sec==123 && status.mtime_sec==456);
    struct linux_statfs_abi filesystem;
    assert(!vfs_path_statfs(&root,&filesystem) && filesystem.f_type==0x01021994);
    assert(provider_stats && provider_permissions && provider_times==1 && provider_statfs==1);
    assert(!vfs_path_truncate(&found,3));
    assert(!vfs_path_stat(&found,&status) && status.st_size==3);
    assert(provider_writes==1 && provider_truncates==1);
    assert(!vfs_path_link(&ns,&found,&root,"provider-hard"));
    assert(!vfs_path_rename(&ns,&found,&root,"provider-moved"));
    assert(!vfs_path_remove(&ns,&found,false));vfs_path_put(&found);
    assert(!vfs_path_lookup_child(&root,"provider-hard",&found));
    assert(!vfs_path_stat(&found,&status) && status.st_size==3 && status.st_nlink==1);
    assert(!vfs_path_remove(&ns,&found,false));vfs_path_put(&found);
    assert(provider_creates==1 && provider_removes==2 && provider_renames==1 && provider_links==1);
    vfs_path_put(&root);assert(!vfs_namespace_destroy(&ns));
    assert(provider_roots==1 && provider_lookups>=1);
    assert(provider_holds && provider_holds==provider_puts);
    volume->fs_ops=counted_provider;
}

/** @brief Check mountinfo against fixture-provided native or anonymous dev_t.
 * @param ns Actual namespace. @param root Retained root path.
 * @param type Expected filesystem type. @param flags Expected attachment policy.
 * Memory disks use their real registered major/minor; tmpfs remains anonymous.
 */
static void real_mount_description(struct vfs_namespace *ns,const struct vfs_path *root,
                                   const char *type,const char *flags)
{
    char text[1024],wanted[128];uint32_t count=0;
    assert(!vfs_read_mount_table(ns,root,true,0,text,sizeof(text)-1,&count));text[count]=0;
    uint32_t major=0,minor=1;
    if(strcmp(type,"tmpfs")) {
        const struct test_memory_disk *disk=test_memory_disk(vfs_path_context(root));
        major=1;minor=disk->registration.info.controller;
    }
    const uint64_t id=vfs_path_mount_id(root);
    snprintf(wanted,sizeof(wanted),"%" PRIu64 " %" PRIu64 " %u:%u / / %s - %s ",
             id,id,major,minor,flags,type);
    assert(strstr(text,wanted));
}
/* This inode-only fixture creates no VMAs. Observe the real resize
 * notification at the MM boundary; mapped truncation has separate VM tests. */
static unsigned unmapped_truncate_notifications;
void sched_truncate_file_mappings(const struct storage_node *node,uint64_t size)
{
    assert(node && node->type==RELIEFOS_FS_TYPE_FILE && size<=INT64_MAX);
    ++unmapped_truncate_notifications;
}
/* PTYs use the production core and descriptors. This fixture has one actor,
 * no asynchronous console hardware and no other scheduler terminal owners. */
static struct task *devpts_actor;
static struct task *cgroup_tasks[2];
struct kernel_spinlock scheduler_lock;
/** @brief The synchronous VFS fixture has no elapsed CPU time or CPU owners. */
void sched_cpu_accounting_sync_locked(void) { assert(scheduler_lock.state); }
/** @brief Read the fixture clock while the cgroup code owns the scheduler lock. */
uint64_t fair_now(void) { assert(scheduler_lock.state); return time_uptime_us(); }
/** @brief Record a scheduler invalidation without sending an IPI in the fixture. */
void sched_request_reschedule_all_online(void) { assert(scheduler_lock.state); }
bool console_vga_text_mode;
/** @brief Reject an unexpected blocked scheduler actor in the synchronous fixture.
 * @param task Unexpected waiter. */
void sched_wake_interruptible(struct task *task) { (void)task; abort(); }
const struct framebuffer *framebuffer_get(void) { return NULL; }
void kernel_spin_init(struct kernel_spinlock *lock) { lock->state = 0; }
void console_vt_write(uint32_t number, const char *text, size_t count)
{ (void)number; (void)text; (void)count; }
void console_vt_append(uint32_t number, const char *text, size_t count)
{ console_vt_write(number, text, count); }
void console_vt_flush(uint32_t number) { (void)number; }
/** @brief Return the cgroup scenario's current actor; other cases run as kernel. */
struct task *sched_current_task(void) { return cgroup_tasks[0]; }
/** @brief Enumerate the two user threads enrolled in the cgroup scenario. */
struct task *sched_task_at(uint32_t index) { return index < 2 ? cgroup_tasks[index] : NULL; }
/** @brief The cgroup fixture does not install resident user mappings. */
uint64_t address_space_user_resident_kib(const struct address_space *as)
{ (void)as; return 0; }
/** @brief Resolve a modeled PID without changing scheduler ownership. */
struct task *sched_find(uint32_t pid)
{
    for (uint32_t i = 0; i < 2; ++i)
        if (cgroup_tasks[i] && cgroup_tasks[i]->pid == pid) return cgroup_tasks[i];
    return devpts_actor && devpts_actor->pid == pid ? devpts_actor : NULL;
}
/** @brief Model the deferred-service handoff; never wake while holding the task lock. */
void kernel_deferred_request(enum kernel_deferred_service service)
{ assert(service == DEFERRED_VFS && !scheduler_lock.state); }
uint32_t sched_pty_reference_count(uint32_t id) { return pty_transfer_count(id, 0); }
uint32_t sched_pty_master_reference_count(uint32_t id) { return pty_transfer_count(id, 1); }
int sched_hangup_user_tasks_for_pty(uint32_t id, uint32_t owner)
{ (void)id; (void)owner; return 0; }
int sched_signal_kernel_group(uint32_t group, int signal)
{ (void)group; (void)signal; return 0; }
int sched_signal_user_process(uint32_t pid, int signal)
{ (void)pid; (void)signal; return 0; }
/** @brief Accept process-directed signal delivery from the cgroup backend.
 * @param target Borrowed process thread. @param signal Linux signal number.
 * @param info Optional signal metadata. @return Zero for a modeled delivery.
 */
int sched_signal_user_process_target(struct task *target, int signal, const struct linux_siginfo *info)
{ (void)target; (void)signal; (void)info; return 0; }
int sched_process_group_orphaned(uint32_t group) { (void)group; return 0; }
void sched_set_controlling_pty(uint32_t pid, uint32_t id)
{ assert(devpts_actor && devpts_actor->pid == pid); devpts_actor->controlling_pty_id = id; }
void task_epoll_remove_pty_description(struct task_pty_description *description)
{ (void)description; }
/** @brief Clear the fixture actor's controlling-terminal identity on hangup.
 * @param id Internal session being detached. */
void sched_clear_controlling_pty(uint32_t id)
{ if (devpts_actor && devpts_actor->controlling_pty_id == id) devpts_actor->controlling_pty_id = 0; }
/** @brief Model the empty advisory-lock and epoll registries in this fixture.
 * @param owner Borrowed open description with no registered watches or locks. */
void syscall_flock_release_owner(struct task_file *owner) { (void)owner; }
/** @brief Observe close against an empty record-lock registry.
 * @param task Borrowed actor. @param descriptor Borrowed descriptor. */
void syscall_record_locks_close(struct task *task, struct task_file *descriptor)
{ (void)task; (void)descriptor; }
/** @brief Observe final close against the empty OFD lock registry.
 * @param file Borrowed retiring description. */
void syscall_record_locks_release(struct task_file *file) { (void)file; }
/** @brief Retire an unwatched description in this fixture.
 * @param description Borrowed open description. */
void task_epoll_remove_file_description(struct task_file *description) { (void)description; }
/** @brief Reject use of an unmodelled epoll object.
 * @param epoll Unexpected owned object. */
void task_epoll_destroy(struct task_epoll *epoll) { (void)epoll; abort(); }
/** @brief Reject use of an unmodelled pidfd identity.
 * @param identity Unexpected owned identity. */
void sched_task_pidfd_put(struct task_identity *identity) { (void)identity; abort(); }
/** @brief Reject release of an unmodelled input grab.
 * @param kind Unexpected device kind. @param token Unexpected grab identity. */
void input_evdev_release(uint32_t kind, uint64_t token) { (void)kind; (void)token; abort(); }
/** @brief Check that generic close has no pipe resource to release.
 * @param file Borrowed fixture description. */
void task_pipe_release(struct task_file *file) { assert(!(file->flags & TASK_FILE_FLAG_PIPE)); }
/** @brief Check that generic close has no Unix socket resource to release.
 * @param file Borrowed fixture description. */
void task_socket_release(struct task_file *file) { assert(!(file->flags & TASK_FILE_FLAG_SOCKET_UNIX)); }
/** @brief Check that generic close has no Internet socket resource to release.
 * @param file Borrowed fixture description. */
void task_inet_release(struct task_file *file) { assert(!(file->flags & TASK_FILE_FLAG_SOCKET_INET)); }
/** @brief Check that generic close has no shared-memory device to release.
 * @param file Borrowed fixture description. */
void task_shm_release(struct task_file *file) { assert(!task_device_is(file, STORAGE_DEV_KIND_SHM)); }
/** @brief Model the empty queued-socket collector. */
void task_socket_collect(void) {}
/* The device entry point must route these tests to a real PTY endpoint. */
int task_shm_attach(struct task_file *file, uint32_t size)
{ (void)file; (void)size; abort(); }
/** @brief Reject anonymous shmem in the regular-file mount fixture.
 * @param file Unexpected destination OFD. @param path Unexpected memfd path.
 * @return Does not return; the fixture does not create a memfd.
 */
int task_shm_reopen(struct task_file *file,const struct vfs_path *path)
{ (void)file; (void)path; abort(); }
/** @brief Reject FIFO rendezvous in the regular-file mount fixture.
 * @param task Unexpected caller. @param node Unexpected FIFO, nullable on retry.
 * @param flags Unexpected open flags. @param path Unexpected diagnostic name.
 * @return Does not return; the fixture does not open FIFOs.
 */
int task_fifo_open(struct task *task,const struct storage_node *node,uint32_t flags,const char *path)
{ (void)task; (void)node; (void)flags; (void)path; abort(); }
int task_pipe_open(struct task *task,const struct vfs_path *path,uint32_t flags)
{ (void)task; (void)path; (void)flags; abort(); }
uint64_t input_evdev_cursor_now(void) { abort(); }
uint32_t task_evdev_vt_hint(const struct task *task) { (void)task; abort(); }

static uint64_t filesystem_sector_reads;
static uintptr_t lookup_user_base;
static size_t lookup_user_bytes;
static uintptr_t statx_wait_output;
bool user_range_ok(uint64_t address,uint64_t length)
{
    if(!length)return true;
    if(!lookup_user_bytes || lookup_user_base>UINT64_MAX-(lookup_user_bytes-1))return false;
    /* Usercopy admits mapped pages, rather than individual C objects. Zero
     * lookup_user_bytes still models an unmap between syscall retries. */
    uint64_t first=(uint64_t)lookup_user_base & ~UINT64_C(4095);
    uint64_t last=((uint64_t)lookup_user_base+lookup_user_bytes-1) | UINT64_C(4095);
    return address>=first && address<=last && length-1<=last-address;
}
size_t user_strlen(const char *text,size_t maximum)
{
    for(size_t i=0;i<maximum;++i) {
        if(!user_range_ok((uintptr_t)text+i,1))return maximum;
        if(!text[i])return i;
    }
    return maximum;
}
static bool lookup_should_wait;
/* Physical completion boundary: the controller has already cleared PxCI,
 * but the task still owns its pending record and an actual wait-queue link. */
static struct task *lookup_queued_task;
static struct kernel_wait_queue lookup_waiters={.lock=KERNEL_SPINLOCK_INIT};
static struct ahci_hba_port lookup_completed_port;
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock,uint64_t *flags)
{assert(!lock->state);lock->state=1;*flags=0;}
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock,uint64_t flags)
{assert(lock->state && !flags);lock->state=0;}
void sched_block_current(void){abort();}
void sched_sleep_current_until(uint64_t wake_tick){(void)wake_tick;abort();}
void sched_signal_wait_current(uint64_t deadline){(void)deadline;abort();}
bool user_range_writable(uint64_t address,uint64_t length)
{return user_range_ok(address,length);}
/** @brief Model a resident input and one contended statx output page. */
int user_range_readable(uint64_t address,uint64_t length)
{
    if(statx_wait_output && address==statx_wait_output)return -EAGAIN;
    return user_range_ok(address,length) ? 0 : -EFAULT;
}
static unsigned readlink_waits;
static struct storage_node sync_expected;
static unsigned sync_errors;
static int failed_inode_sync(void *context,const struct storage_node *node,bool filesystem,bool data_only)
{
    assert(context && node->volume_id==sync_expected.volume_id && node->first_cluster==sync_expected.first_cluster);
    (void)filesystem;(void)data_only;++sync_errors;return -EIO;
}
static struct storage_volume *no_post_create_volume;
static uint64_t no_post_create_parent;
static const char *no_post_create_name;
static unsigned post_create_reads;
/* Only the deferred-final-flush test reaches a hardware cache-flush boundary.
 * No controller registers or DMA are emulated by the VFS fixture. */
static unsigned retirement_flush_calls;
static bool retirement_flush_failure;
static int retirement_read(void *context,uint64_t first,uint32_t count,void *buffer)
{(void)context;(void)first;(void)count;(void)buffer;abort();}
static int retirement_write(void *context,uint64_t first,uint32_t count,const void *buffer)
{(void)context;(void)first;(void)count;(void)buffer;abort();}
static int retirement_flush(void *context)
{
    assert(context==&retirement_flush_calls && storage_transport_lock.state);++retirement_flush_calls;
    return retirement_flush_failure ? -EIO : 0;
}
static const struct block_device_operations retirement_operations={
    .read=retirement_read,.write=retirement_write,.flush=retirement_flush};
static struct block_device_registration retirement_registration={
    .info={.blocks=8,.block_size=512,.max_blocks=8},.operations=&retirement_operations,.context=&retirement_flush_calls};
/* A journal commit reads its recovery flag before its first physical write.
 * Emulate the real single-CPU transport's resumable read only during this test;
 * all disk-format, journal, cache and metadata code remains production code. */
static bool metadata_async_read_probe;
static unsigned metadata_commit_reads,metadata_resumable_reads;
/* With a virtio-style resumable read, journal loading must not fall back to read-only. */
static bool mount_journal_read_probe;
static unsigned mount_journal_reads;
static bool access_stat_failure;
static unsigned access_stat_failures;
int __real_storage_inode_stat(const struct storage_node *node,struct linux_stat_abi *value);
int __wrap_storage_inode_stat(const struct storage_node *node,struct linux_stat_abi *value)
{
    if(access_stat_failure){++access_stat_failures;return -EIO;}
    return __real_storage_inode_stat(node,value);
}
int __real_storage_read_device(const struct storage_volume *volume,uint64_t lba,uint32_t count,void *buffer);
int __wrap_storage_read_device(const struct storage_volume *volume,uint64_t lba,uint32_t count,void *buffer)
{
    if(metadata_async_read_probe) {
        ++metadata_commit_reads;
        if(storage_async_can_yield()){++metadata_resumable_reads;return -EAGAIN;}
    }
    if(mount_journal_read_probe && volume->ext4.journal) {
        ++mount_journal_reads;
        if(storage_async_can_yield())return -EAGAIN;
    }
    return __real_storage_read_device(volume,lba,count,buffer);
}
int __real_storage_ext4_read_inode(struct storage_volume *volume,uint64_t ino,struct ext4_inode_view *out);
int __wrap_storage_ext4_read_inode(struct storage_volume *volume,uint64_t ino,struct ext4_inode_view *out)
{
    uint64_t published=0;
    if(volume==no_post_create_volume && no_post_create_name &&
       !storage_ext4_dir_lookup(volume,no_post_create_parent,no_post_create_name,&published,NULL) && published==ino) {
        ++post_create_reads;return -ENOMEM;
    }
    return __real_storage_ext4_read_inode(volume,ino,out);
}
static int (*native_readlink)(void *,const struct storage_node *,char *,size_t,size_t *);
static int readlink_with_wait(void *context,const struct storage_node *node,char *buffer,size_t capacity,size_t *length)
{
    if(readlink_waits){--readlink_waits;*length=0;return -EAGAIN;}
    return native_readlink(context,node,buffer,capacity,length);
}
static void lookup_cancel(void *context,uint32_t pid)
{assert(context==&lookup_completed_port);ahci_cancel_task(pid);}
static const struct block_device_operations lookup_block_ops={.read=retirement_read,.cancel=lookup_cancel};
static const struct block_device_registration lookup_block_registration={
    .info={.device=0x123400,.blocks=8,.block_size=512,.max_blocks=1,.flags=BLOCK_DEVICE_READ_ONLY},
    .operations=&lookup_block_ops,.context=&lookup_completed_port};
static int lookup_with_wait(void *context,const struct storage_node *parent,const char *name,struct storage_node *out)
{
    if(lookup_should_wait) {
        lookup_should_wait=false;
        if(lookup_queued_task) {
            assert(!kernel_wait_queue_add(&lookup_waiters,lookup_queued_task));
            storage_task_io_owner=lookup_queued_task->pid;
            ahci_pending_command=(struct ahci_pending_command){.active=1,
                .owner_pid=lookup_queued_task->pid,.port=&lookup_completed_port};
        }
        return -EAGAIN;
    }
    return storage_backend_lookup(context,parent,name,out);
}
int storage_read_sectors(uint64_t lba,uint32_t sectors,void *buffer)
{
    ++filesystem_sector_reads;
    return storage_reference_hardware_sectors(lba,sectors,buffer);
}

/* Replace only the optical block transport, preserving the ISO parser,
 * inode table, namespace walker and file read implementation. */
static const uint8_t *iso_image;
static size_t iso_image_size;
static unsigned iso_read_requests;
static uint32_t iso_max_read_blocks;
int storage_read_iso_blocks(uint64_t lba,uint32_t blocks,void *buffer)
{
    ++iso_read_requests;
    if (iso_max_read_blocks && blocks > iso_max_read_blocks) return -EIO;
    if(lba>SIZE_MAX/2048 || (size_t)blocks>SIZE_MAX/2048)return -5;
    size_t offset=(size_t)lba*2048,length=(size_t)blocks*2048;
    if(offset>iso_image_size || length>iso_image_size-offset)return -5;
    memcpy(buffer,iso_image+offset,length);return 0;
}
static void iso_filesystem(const char *input)
{
    FILE *file=fopen(input,"rb");assert(file && !fseek(file,0,SEEK_END));
    long bytes=ftell(file);assert(bytes>0 && !fseek(file,0,SEEK_SET));
    uint8_t *image=malloc((size_t)bytes);assert(image);
    assert(fread(image,1,(size_t)bytes,file)==(size_t)bytes && !fclose(file));
    iso_image=image;iso_image_size=(size_t)bytes;
    struct storage_volume *volume=&g_volumes[0];
    *volume=(struct storage_volume){.volume_id=0};test_memory_bind(volume,image,(uint64_t)bytes);g_active_volume=volume;
    assert(!iso9660_mount());volume->fs_ops=&storage_iso_ops;volume->ready=true;
    struct storage_node value;memset(&value,0xa5,sizeof(value));
    assert(!iso9660_find_in_dir(volume->iso_root_extent,volume->iso_root_size,"demo.ko",&value));
    assert(!value.mount_generation && !value.inode_generation);
    struct storage_inode_ref *pin=NULL;
    assert(!storage_inode_get(&value,&pin) && pin);
    assert(storage_inode_volume_busy(0));
    assert(storage_inode_write_get(pin)==-EROFS);
    assert(!storage_inode_deny_write(pin));storage_inode_allow_write(pin);
    assert(!storage_inode_put(pin) && !storage_inode_volume_busy(0));
    struct vfs_mount *mount=NULL;struct vfs_namespace ns={0};
    assert(!storage_create_vfs_mount(volume,NULL,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    struct vfs_path root={0},held={0};assert(!vfs_namespace_root(&ns,&root));
    assert(!vfs_path_lookup(&ns,&root,&root,"demo.ko",VFS_LOOKUP_FOLLOW,&held));
    real_mount_description(&ns,&root,"iso9660","ro");
    char content[64]={0};uint32_t got=0;
    assert(!vfs_path_read(&held,0,content,sizeof(content),&got));
    assert(got==28 && !memcmp(content,"native module snapshot data!",28));
    const void *copy=NULL;size_t length=0;
    assert(!vfs_kernel_read_file(&ns,"/demo.ko",&copy,&length) && length==28 && !memcmp(copy,content,28));
    vfs_kernel_file_free(copy,length);
    vfs_path_put(&held);
    assert(!vfs_path_lookup(&ns,&root,&root,"payload.bin",VFS_LOOKUP_FOLLOW,&held));
    uint8_t page[4096];
    unsigned requests = iso_read_requests;
    assert(!vfs_path_read(&held,0,page,sizeof(page),&got) && got == sizeof(page));
    assert(page[0] == 0 && page[2047] == 0 && page[2048] == 1 && page[4095] == 1);
    assert(!vfs_path_read(&held,sizeof(page),page,sizeof(page),&got) && got == sizeof(page));
    assert(page[0] == 2 && page[2047] == 2 && page[2048] == 3 && page[4095] == 3);
    assert(iso_read_requests == requests + 1);
    iso_max_read_blocks = 2;
    requests = iso_read_requests;
    assert(!vfs_path_read(&held,32 * 2048,page,sizeof(page),&got) && got == sizeof(page));
    assert(page[0] == 32 && page[2047] == 32 && page[2048] == 33 && page[4095] == 33);
    assert(iso_read_requests == requests + 2);
    iso_max_read_blocks = 0;
    assert(!vfs_path_read(&held,40 * 2048 - 1,page,sizeof(page),&got) && got == 1 && page[0] == 39);
    vfs_path_put(&held);vfs_path_put(&root);assert(!vfs_namespace_destroy(&ns));
    assert(!storage_inode_volume_busy(0));
    assert(test_memory_detach(volume)==image);free(image);iso_image=NULL;iso_image_size=0;
    puts("PASS real ISO9660 namespace/inode pins: initialized node identity, readonly writer rejection and exact file payload");
}

static void writer_leases(const struct storage_node *node)
{
    struct storage_inode_ref *first=NULL,*alias=NULL;
    assert(!storage_inode_get(node,&first) && first);
    assert(!storage_inode_get(node,&alias) && alias==first);
    assert(!storage_inode_write_get(first) && !storage_inode_write_get(alias));
    assert(storage_inode_deny_write(alias)==-ETXTBSY);
    storage_inode_write_put(first);
    assert(storage_inode_deny_write(first)==-ETXTBSY);
    storage_inode_write_put(alias);
    assert(!storage_inode_deny_write(first) && !storage_inode_deny_write(alias));
    assert(storage_inode_write_get(first)==-ETXTBSY);
    storage_inode_allow_write(first);
    assert(storage_inode_write_get(alias)==-ETXTBSY);
    storage_inode_allow_write(alias);
    assert(!storage_inode_write_get(first));storage_inode_write_put(first);
    assert(!storage_inode_put(first) && !storage_inode_put(alias));
}

/* Characterize a generated/captured provider at its documented callback
 * boundary while all actual path/inode/FS implementations remain linked. */
static const struct vfs_backend_ops *kernel_read_native;
static unsigned kernel_read_opens,kernel_read_closes,kernel_read_calls;
static unsigned kernel_read_error_after;
static bool kernel_read_short_eof;
static unsigned kernel_read_size_override;
static char kernel_read_capture_token;
static int kernel_capture_open(void *context,const struct storage_node *node,uint32_t flags,void **out)
{
    assert(context && node && flags==LINUX_O_RDONLY && !storage_io_async_context);
    ++kernel_read_opens;*out=&kernel_read_capture_token;return 0;
}
static int kernel_capture_read(void *context,const struct storage_node *node,void *state,
                                uint64_t offset,void *buffer,uint32_t capacity,uint32_t *got,uint64_t flags)
{
    assert(state==&kernel_read_capture_token && !storage_io_async_context);++kernel_read_calls;
    *got=0;if(kernel_read_error_after && kernel_read_calls>=kernel_read_error_after)return -EIO;
    if(kernel_read_short_eof && kernel_read_calls>1)return 0;
    return kernel_read_native->read(context,node,offset,buffer,capacity>2 ? 2 : capacity,got,flags);
}
static void kernel_capture_close(void *context,const struct storage_node *node,void *state)
{
    assert(context && node && state==&kernel_read_capture_token && !storage_io_async_context);++kernel_read_closes;
}
static int kernel_capture_stat(void *context,const struct vfs_path *path,struct linux_stat_abi *value)
{
    int rc=kernel_read_native->getattr(context,path,value);
    if(!rc && kernel_read_size_override)value->st_size=kernel_read_size_override==1 ? UINT64_C(0x100000004) : INT64_MAX;
    return rc;
}
static void kernel_mutation_objects(const struct vfs_path *directory)
{
    struct vfs_namespace *ns=directory->mount->ns;struct vfs_path root={0},child={0},file={0};
    char parent[512],name[560],data_name[576];assert(!vfs_namespace_root(ns,&root));
    assert(!vfs_path_format(ns,&root,directory,parent,sizeof(parent)));
    snprintf(name,sizeof(name),"%s/kernel-controls",parent);snprintf(data_name,sizeof(data_name),"%s/data",name);
    assert(!vfs_kernel_mkdir(ns,name,0750) && vfs_kernel_mkdir(ns,name,0750)==-EEXIST);
    storage_io_async_context=true;storage_io_write_started=false;
    assert(!vfs_kernel_write_file(ns,data_name,"control",7));
    assert(storage_io_async_context && storage_io_write_started);
    storage_io_async_context=false;storage_io_write_started=false;
    assert(!vfs_path_lookup(ns,&root,&root,name,0,&child));
    assert(!vfs_path_lookup(ns,&root,&root,data_name,0,&file));
    struct reliefos_permissions mode={0700,2345,3456},got;
    if (vfs_path_node(&file)->flags & (STORAGE_NODE_FLAG_FAT32 | STORAGE_NODE_FLAG_EXFAT)) {
        assert(vfs_path_permissions(&file,&mode,true)==-EPERM);
        assert(!vfs_path_permissions(&file,&mode,false));
    } else {
        assert(!vfs_path_permissions(&file,&mode,true));
    }
    assert(!vfs_kernel_write_file(ns,data_name,"kept",4));
    assert(!vfs_path_permissions(&file,&got,false) && !memcmp(&mode,&got,sizeof(mode)));
    const void *data=NULL;size_t length=0;
    assert(!vfs_kernel_read_file(ns,data_name,&data,&length) && length==4 && !memcmp(data,"kept",4));vfs_kernel_file_free(data,length);
    struct storage_inode_ref *pin=NULL;assert(!storage_inode_get(vfs_path_node(&file),&pin) && pin);
    assert(!storage_inode_deny_write(pin));
    assert(vfs_kernel_write_file(ns,data_name,"denied",6)==-ETXTBSY);
    storage_inode_allow_write(pin);assert(!storage_inode_put(pin));
    assert(!vfs_kernel_read_file(ns,data_name,&data,&length) && length==4 && !memcmp(data,"kept",4));vfs_kernel_file_free(data,length);
    uint64_t flags=vfs_path_mount_flags(directory);
    assert(!vfs_path_remount(directory,flags|MS_RDONLY));
    assert(vfs_kernel_write_file(ns,data_name,"denied",6)==-EROFS);
    assert(vfs_kernel_unlink(ns,data_name)==-EROFS);
    assert(!vfs_path_remount(directory,flags));
    assert(!vfs_kernel_write_file(ns,data_name,NULL,0));
    assert(!vfs_kernel_read_file(ns,data_name,&data,&length) && data && !length);vfs_kernel_file_free(data,length);
    assert(!vfs_kernel_unlink(ns,data_name) && vfs_kernel_unlink(ns,data_name)==-ENOENT);
    vfs_path_put(&file);assert(!vfs_path_remove(ns,&child,true));vfs_path_put(&child);vfs_path_put(&root);
}
static void kernel_read_objects(const struct vfs_path *file,bool visible)
{
    struct vfs_namespace *ns=file->mount->ns;struct vfs_path root={0};char name[512],bytes[8]={0};
    assert(!vfs_namespace_root(ns,&root) && !vfs_path_format(ns,&root,file,name,sizeof(name)));
    const void *data=(void *)1;size_t length=99;uint32_t got=99;
    if(!visible) {
        assert(vfs_kernel_read_file(ns,name,&data,&length)==-ENOENT && !data && !length);
        vfs_path_put(&root);return; /* Held covered inode cannot replace namespace lookup. */
    }
    assert(!vfs_kernel_read_file(ns,name,&data,&length) && data && length==4 && !memcmp(data,"data",4));
    vfs_kernel_file_free(data,length);
    assert(!vfs_kernel_read(ns,name,1,bytes,2,&got) && got==2 && !memcmp(bytes,"at",2));
    assert(!vfs_kernel_read(ns,name,4,bytes,sizeof(bytes),&got) && !got);
    assert(vfs_kernel_read_file(NULL,name,&data,&length)==-ENODEV && !data && !length);
    assert(vfs_kernel_read_file(ns,"relative",&data,&length)==-EINVAL && !data && !length);
    assert(vfs_kernel_read_file(ns,"/",&data,&length)==-EISDIR && !data && !length);
    assert(vfs_kernel_read(ns,name,0,NULL,1,&got)==-EINVAL && !got);
    kernel_read_native=file->mount->ops;struct vfs_backend_ops capture=*kernel_read_native;
    capture.file_open=kernel_capture_open;capture.file_read=kernel_capture_read;capture.file_close=kernel_capture_close;
    capture.getattr=kernel_capture_stat;file->mount->ops=&capture;
    kernel_read_calls=0;
    assert(vfs_kernel_read_file_bounded(ns,name,3,&data,&length)==-EFBIG && !data && !length);
    assert(!kernel_read_calls && kernel_read_opens==kernel_read_closes);
    assert(!vfs_kernel_read_file_bounded(ns,name,4,&data,&length) && length==4 && !memcmp(data,"data",4));
    vfs_kernel_file_free(data,length);
    kernel_read_size_override=1;kernel_read_calls=0;
    assert(vfs_kernel_read_file_bounded(ns,name,4096,&data,&length)==-EFBIG && !data && !length);
    assert(!kernel_read_calls && kernel_read_opens==kernel_read_closes);
    kernel_read_size_override=0;
    unsigned passed=0;
    for(int budget=0;budget<18;++budget) {
        uint64_t refs=file->mount->references;unsigned opens=kernel_read_opens,closes=kernel_read_closes;
        storage_io_async_context=true;storage_io_write_started=budget&1;kernel_read_calls=0;test_fail_heap_after=budget;
        int rc=vfs_kernel_read_file(ns,name,&data,&length);test_fail_heap_after=-1;
        assert(storage_io_async_context && storage_io_write_started==(bool)(budget&1));
        storage_io_async_context=false;storage_io_write_started=false;
        assert(kernel_read_opens-opens==kernel_read_closes-closes && file->mount->references==refs);
        if(rc)assert(rc==-ENOMEM && !data && !length);
        else {assert(data && length==4 && !memcmp(data,"data",4) && kernel_read_calls==2);++passed;vfs_kernel_file_free(data,length);}
    }
    assert(passed);
    for(unsigned mode=0;mode<2;++mode) {
        kernel_read_calls=0;kernel_read_error_after=mode ? 0 : 2;kernel_read_short_eof=mode;
        assert(vfs_kernel_read_file(ns,name,&data,&length)==-EIO && !data && !length);
        assert(kernel_read_calls==2 && kernel_read_opens==kernel_read_closes);
    }
    kernel_read_error_after=0;kernel_read_short_eof=false;
    kernel_read_size_override=1;test_fail_cache_alloc=true;
    assert(vfs_kernel_read_file(ns,name,&data,&length)==-ENOMEM && !data && !length);
    kernel_read_size_override=2;
    assert(vfs_kernel_read_file(ns,name,&data,&length)==-EFBIG && !data && !length);
    kernel_read_size_override=0;test_fail_cache_alloc=false;
    assert(kernel_read_opens==kernel_read_closes);
    file->mount->ops=kernel_read_native;vfs_path_put(&root);
}
static int search_held_directory(void *context,const struct vfs_path *path)
{return fs_permissions_check_path(context,path,FS_ACCESS_EXEC,false);}
static void create_held_file(const struct vfs_path *directory,bool visible)
{
    bool fat_family = vfs_path_node(directory)->flags & (STORAGE_NODE_FLAG_FAT32 | STORAGE_NODE_FLAG_EXFAT);
    struct reliefos_permissions directory_mode;
    assert(!vfs_path_permissions(directory, &directory_mode, false));
    const uint32_t expected_uid = fat_family ? directory_mode.uid : 1901;
    const uint32_t expected_gid = fat_family ? directory_mode.gid : 2901;
    const uint32_t file_mode = fat_family ? 0755 : 0670;
    const uint32_t child_mode = fat_family ? directory_mode.mode : 02750;
    if(vfs_path_node(directory)->flags&STORAGE_NODE_FLAG_TMPFS) {
        struct reliefos_permissions atomic_mode={0600,1901,2901};
        for(int budget=0;budget<12;++budget) {
            struct vfs_path published={0},lookup={0};
            test_fail_heap_after=budget;
            int rc=vfs_path_create_node(directory,"atomic-endpoint",LINUX_S_IFSOCK,&atomic_mode,NULL,&published);
            test_fail_heap_after=-1;
            if(rc) {
                assert(rc==-ENOMEM && !published.mount);
                assert(vfs_path_lookup_child(directory,"atomic-endpoint",&lookup)==-ENOENT);
            } else {
                assert(!vfs_path_remove(directory->mount->ns,&published,false));vfs_path_put(&published);
            }
        }
        for(int budget=0;budget<12;++budget) {
            struct vfs_path published={0},lookup={0};
            test_fail_heap_after=budget;
            int rc=vfs_path_create_device(directory,"atomic-device",LINUX_S_IFCHR,&atomic_mode,0xabcabcde,&published);
            test_fail_heap_after=-1;
            if(rc) {
                assert(rc==-ENOMEM && !published.mount);
                assert(vfs_path_lookup_child(directory,"atomic-device",&lookup)==-ENOENT);
            } else {
                assert(!vfs_path_remove(directory->mount->ns,&published,false));vfs_path_put(&published);
            }
        }
        struct vfs_path rejected=*directory;
        assert(vfs_path_create_node(directory,"invalid-device",LINUX_S_IFCHR,&atomic_mode,NULL,&rejected)==-EOPNOTSUPP);
        assert(!rejected.mount && !rejected.dentry);
        rejected=*directory;
        assert(vfs_path_create_device(directory,"invalid-device",LINUX_S_IFREG,&atomic_mode,0,&rejected)==-EINVAL);
        assert(!rejected.mount && !rejected.dentry);
    }
    if(vfs_path_node(directory)->flags&STORAGE_NODE_FLAG_EXT2) {
        no_post_create_volume=&g_volumes[vfs_path_node(directory)->volume_id];
        no_post_create_parent=vfs_path_node(directory)->first_cluster;no_post_create_name="commit-result";
        struct reliefos_permissions committed={0750,1901,2901};struct vfs_path result={0};
        assert(!vfs_path_create_node(directory,no_post_create_name,LINUX_S_IFDIR,&committed,NULL,&result));
        assert(!post_create_reads);
        no_post_create_volume=NULL;no_post_create_name=NULL;
        assert(!vfs_path_remove(result.mount->ns,&result,true));vfs_path_put(&result);
    }
    struct reliefos_permissions mode={0670,1901,2901},got;
    struct vfs_path file={0},collision={0};
    const struct vfs_backend_ops *native=directory->mount->ops;
    struct vfs_backend_ops waiting=*native;waiting.lookup=lookup_with_wait;
    directory->mount->ops=&waiting;lookup_should_wait=true;
    assert(!vfs_path_new_file(directory,"direct-new",&mode,&file));
    assert(lookup_should_wait);lookup_should_wait=false;directory->mount->ops=native;
    assert(vfs_path_node(&file)->type==RELIEFOS_FS_TYPE_FILE && !vfs_path_node(&file)->size);
    assert(!vfs_path_permissions(&file,&got,false) && got.mode==file_mode && got.uid==expected_uid && got.gid==expected_gid);
    if(visible) {
        kernel_mutation_objects(directory);
        struct vfs_path root={0};char name[512];const void *empty=NULL;size_t length=99;
        assert(!vfs_namespace_root(directory->mount->ns,&root));
        assert(!vfs_path_format(directory->mount->ns,&root,&file,name,sizeof(name)));
        assert(!vfs_kernel_read_file(directory->mount->ns,name,&empty,&length) && empty && !length);
        vfs_kernel_file_free(empty,length);vfs_path_put(&root);
    }
    struct linux_stat_abi before,after;struct linux_statfs_abi filesystem;
    assert(!vfs_path_stat(&file,&before) && !before.st_size && before.st_ino &&
        (before.st_mode&07777)==file_mode && before.st_uid==expected_uid && before.st_gid==expected_gid);
    uint32_t count=0;
    assert(!vfs_path_write(&file,0,"data",4,&count) && count==4);
    kernel_read_objects(&file,visible);
    assert(!vfs_path_stat(&file,&after) && after.st_size==4 && after.st_ino==before.st_ino);
    unsigned notifications=unmapped_truncate_notifications;
    assert(!vfs_path_truncate(&file,2));
    if(vfs_path_node(&file)->flags&STORAGE_NODE_FLAG_TMPFS)
        assert(unmapped_truncate_notifications==notifications+1);
    assert(!vfs_path_stat(&file,&after) && after.st_size==2 && after.st_ino==before.st_ino);
    /* A different inode handle extends the file without refreshing this
     * path's cached node. The executable source needs the real size/data. */
    struct storage_node alias=*vfs_path_node(&file);uint32_t appended=0;
    assert(!storage_write_held_node(&alias,2,"tail",4,&appended) && appended==4);
    struct vfs_exec_source *image=NULL;
    assert(!vfs_exec_source_open(&file,&image) && image);
    assert(vfs_exec_source_node(image)->size==6);
    assert(storage_inode_write_get(file.dentry->backend_pin)==-ETXTBSY);
    struct vfs_exec_source *retained_image=vfs_exec_source_get(image);vfs_exec_source_put(image);
    char image_bytes[16]={0};uint32_t image_read=0;
    assert(!vfs_exec_source_read(retained_image,0,image_bytes,sizeof(image_bytes),&image_read) &&
        image_read==6 && !memcmp(image_bytes,"datail",6));
    vfs_exec_source_put(retained_image);
    struct storage_read_cursor cursor={0};char sequential[8]={0};uint32_t sequential_read=0;
    assert(!vfs_path_read_cursor(&file,0,sequential,2,&sequential_read,&cursor) && sequential_read==2);
    assert(!vfs_path_read_cursor(&file,2,sequential+2,4,&sequential_read,&cursor) && sequential_read==4 &&
        !memcmp(sequential,"datail",6));
    struct vfs_backend_ops fallback=*native;fallback.read_cursor=NULL;
    directory->mount->ops=&fallback;cursor.valid=1;
    assert(!vfs_path_read_cursor(&file,0,sequential,sizeof(sequential),&sequential_read,&cursor) &&
        sequential_read==6 && !cursor.valid && !memcmp(sequential,"datail",6));
    directory->mount->ops=native;
    assert(!storage_inode_write_get(file.dentry->backend_pin));
    image=(void *)1;
    assert(vfs_exec_source_open(&file,&image)==-ETXTBSY && !image);
    storage_inode_write_put(file.dentry->backend_pin);
    assert(!vfs_path_truncate(&file,2));
    assert(!vfs_path_fallocate(&file,0,3,8190));
    assert(!vfs_path_stat(&file,&after) && after.st_size==8193);
    assert(!vfs_path_sync(&file,false,false));
    assert(!vfs_path_sync(&file,true,false));
    assert(!vfs_path_statfs(&file,&filesystem) && filesystem.f_type && filesystem.f_bsize>0);
    if(vfs_path_node(&file)->flags&(STORAGE_NODE_FLAG_TMPFS|STORAGE_NODE_FLAG_EXT2)) {
        assert(!vfs_path_utimens(&file,&(struct linux_timespec){1700000101,0},&(struct linux_timespec){1700000202,0}));
        assert(!vfs_path_stat(&file,&after) && after.atime_sec==1700000101 && after.mtime_sec==1700000202);
        assert(!vfs_path_utimens(&file,NULL,&(struct linux_timespec){1700000303,0}));
        assert(!vfs_path_stat(&file,&after) && after.atime_sec==1700000101 && after.mtime_sec==1700000303);
    }
    mode.mode=0000;
    assert(vfs_path_new_file(directory,"direct-new",&mode,&collision)==-EEXIST);
    assert(!collision.mount && !collision.dentry);
    assert(!vfs_path_permissions(&file,&got,false) && got.mode==file_mode);
    assert(vfs_path_new_file(directory,"../escape",&mode,&collision)==-EINVAL);
    assert(vfs_path_new_file(directory,"..",&mode,&collision)==-EINVAL);
    assert(vfs_path_new_file(directory,"",&mode,&collision)==-EINVAL);
    struct vfs_path replaced={0};struct reliefos_permissions replaced_mode={0644,1801,2801};
    assert(!vfs_path_new_file(directory,"rename-target",&replaced_mode,&replaced));
    assert(!vfs_path_write(&replaced,0,"target",6,&count) && count==6);
    for(int budget=0;budget<2;++budget) {
        test_fail_heap_after=budget;
        int failure=vfs_path_rename(directory->mount->ns,&file,directory,"rename-target");
        test_fail_heap_after=-1;assert(failure==-ENOMEM);
        assert(!strcmp(vfs_path_name(&file),"direct-new"));
        assert(!vfs_path_stat(&replaced,&after) && after.st_nlink && after.st_size==6);
    }
    assert(!vfs_path_rename(directory->mount->ns,&file,directory,"rename-target"));
    assert(!strcmp(vfs_path_name(&file),"rename-target"));
    assert(vfs_path_lookup_child(directory,"direct-new",&collision)==-ENOENT);
    assert(!vfs_path_stat(&replaced,&after) && !after.st_nlink && after.st_size==6);
    char replaced_bytes[8]={0};uint32_t replaced_count=0;
    assert(!vfs_path_read(&replaced,0,replaced_bytes,sizeof(replaced_bytes),&replaced_count) &&
        replaced_count==6 && !memcmp(replaced_bytes,"target",6));
    vfs_path_put(&replaced);
    assert(!vfs_path_rename(directory->mount->ns,&file,directory,"direct-new"));
    struct vfs_path reopened={0};assert(!vfs_path_lookup_child(directory,"direct-new",&reopened));
    assert(!vfs_path_permissions(&reopened,&got,false) && got.mode==file_mode && got.uid==expected_uid && got.gid==expected_gid);
    vfs_path_put(&reopened);
    if(vfs_path_node(directory)->flags&(STORAGE_NODE_FLAG_TMPFS|STORAGE_NODE_FLAG_EXT2)) {
        assert(!vfs_path_link(directory->mount->ns,&file,directory,"hard-alias"));
        struct vfs_path alias={0};assert(!vfs_path_lookup_child(directory,"hard-alias",&alias));
        assert(vfs_path_same_inode(&alias,&file) && !vfs_path_stat(&alias,&after) && after.st_nlink==2);
        assert(!vfs_path_rename(directory->mount->ns,&alias,directory,"direct-new"));
        assert(!strcmp(vfs_path_name(&alias),"hard-alias") && !vfs_path_stat(&file,&after) && after.st_nlink==2);
        assert(!vfs_path_remove(directory->mount->ns,&alias,false));vfs_path_put(&alias);
        assert(!vfs_path_stat(&file,&after) && after.st_nlink==1);
    } else assert(vfs_path_link(directory->mount->ns,&file,directory,"hard-alias")==-EOPNOTSUPP);
    mode=(struct reliefos_permissions){0600,1901,2901};
    assert(!vfs_path_create_node(directory,"create-only",LINUX_S_IFREG,&mode,NULL,NULL));
    struct vfs_path only={0};
    assert(!vfs_path_lookup_child(directory,"create-only",&only));
    assert(!vfs_path_stat(&only,&after) && after.st_uid==expected_uid && after.st_gid==expected_gid &&
           (after.st_mode&07777)==(fat_family ? file_mode : 0600));
    assert(!vfs_path_remove(only.mount->ns,&only,false));vfs_path_put(&only);
    struct vfs_path child={0},nested={0},link={0};
    mode=(struct reliefos_permissions){02750,1901,2901};
    assert(!vfs_path_create_node(directory,"direct-directory",LINUX_S_IFDIR,&mode,NULL,&child));
    assert(vfs_path_link(directory->mount->ns,&child,directory,"directory-alias")==-EPERM);
    assert(!vfs_path_stat(&child,&after) && (after.st_mode&LINUX_S_IFMT)==LINUX_S_IFDIR &&
        (after.st_mode&07777)==child_mode && after.st_uid==expected_uid && after.st_gid==expected_gid);
    mode.mode=0600;
    assert(!vfs_path_create_node(&child,"nested",LINUX_S_IFREG,&mode,NULL,&nested));
    assert(!vfs_path_rename(directory->mount->ns,&nested,directory,"cross-file"));
    assert(!vfs_path_lookup_child(directory,"cross-file",&reopened));
    assert(!vfs_path_permissions(&reopened,&got,false) && got.mode==(fat_family ? file_mode : 0600) &&
           got.uid==expected_uid && got.gid==expected_gid);
    vfs_path_put(&reopened);
    assert(vfs_path_lookup_child(&child,"nested",&collision)==-ENOENT);
    assert(!vfs_path_rename(directory->mount->ns,&nested,&child,"nested"));
    for(unsigned i=0;i<50;++i) {
        char member[32];snprintf(member,sizeof(member),"fanout-%02u",i);
        int creation=vfs_path_create_node(&child,member,LINUX_S_IFREG,&mode,NULL,NULL);
        if(creation)fprintf(stderr,"grown directory create index=%u flags=%#x ino=%u generation=%u size=%llu entry=%#llx rc=%d\n",
            i,vfs_path_node(&child)->flags,vfs_path_node(&child)->first_cluster,vfs_path_node(&child)->inode_generation,
            (unsigned long long)vfs_path_node(&child)->size,(unsigned long long)vfs_path_node(&child)->entry_id,creation);
        assert(!creation);
    }
    struct vfs_path sibling={0};struct reliefos_permissions sibling_mode={02770,1902,2902};
    assert(!vfs_path_create_node(directory,"cross-parent",LINUX_S_IFDIR,&sibling_mode,NULL,&sibling));
    assert(!vfs_path_rename(directory->mount->ns,&child,&sibling,"moved-child"));
    assert(!vfs_path_permissions(&child,&got,false) && got.mode==child_mode && got.uid==expected_uid && got.gid==expected_gid);
    struct vfs_path after_move={0};
    assert(!vfs_path_new_file(&child,"after-move",&mode,&after_move));
    assert(!vfs_path_remove(directory->mount->ns,&after_move,false));vfs_path_put(&after_move);
    assert(!vfs_path_rename(directory->mount->ns,&child,directory,"direct-directory"));
    assert(!vfs_path_remove(directory->mount->ns,&sibling,true));vfs_path_put(&sibling);
    for(unsigned i=0;i<50;++i) {
        char member[32];snprintf(member,sizeof(member),"fanout-%02u",i);
        struct vfs_path old_member={0};assert(!vfs_path_lookup_child(&child,member,&old_member));
        assert(!vfs_path_remove(directory->mount->ns,&old_member,false));vfs_path_put(&old_member);
    }
    assert(vfs_path_rename(directory->mount->ns,&child,&child,"cycle")==-EINVAL);
    assert(!vfs_path_rename(directory->mount->ns,&child,directory,"renamed-directory"));
    assert(!strcmp(vfs_path_name(&child),"renamed-directory"));
    char intrinsic_name[VFS_PATH_MAX];
    assert(!vfs_path_backend_name(&nested,intrinsic_name,sizeof(intrinsic_name)) && strstr(intrinsic_name,"/renamed-directory/nested"));
    assert(!vfs_path_rename(directory->mount->ns,&child,directory,"direct-directory"));
    if(vfs_path_node(&child)->flags&(STORAGE_NODE_FLAG_TMPFS|STORAGE_NODE_FLAG_EXT2)) {
        mode.mode=0777;
        assert(!vfs_path_create_node(&child,"relative",LINUX_S_IFLNK,&mode,"nested",&link));
        char target[16]={0};size_t bytes=0;
        assert(!vfs_path_readlink(&link,target,sizeof(target),&bytes) && bytes==6 && !memcmp(target,"nested",6));
        assert(!vfs_path_remove(child.mount->ns,&link,false));
        vfs_path_put(&link);
    }
    assert(vfs_path_remove(child.mount->ns,&child,true)==-ENOTEMPTY);
    assert(vfs_path_remove(child.mount->ns,&child,false)==-EISDIR);
    assert(vfs_path_remove(child.mount->ns,&nested,true)==-ENOTDIR);
    assert(!vfs_path_remove(child.mount->ns,&nested,false));
    assert(!vfs_path_stat(&nested,&after) && !after.st_nlink);
    int removed_directory=vfs_path_remove(child.mount->ns,&child,true);
    if(removed_directory)fprintf(stderr,"held rmdir failed volume=%u flags=%#x inode=%u generation=%llu rc=%d\n",
        vfs_path_node(&child)->volume_id,vfs_path_node(&child)->flags,vfs_path_node(&child)->first_cluster,
        (unsigned long long)vfs_path_node(&child)->inode_generation,removed_directory);
    assert(!removed_directory);
    assert(!vfs_path_permissions(&child,&got,false) && got.uid==expected_uid && got.gid==expected_gid && got.mode==child_mode);
    assert(vfs_path_remove(child.mount->ns,&child,true)==-ENOENT);
    struct vfs_path orphan={0};
    assert(vfs_path_new_file(&child,"after-rmdir",&mode,&orphan)==-ENOENT && !orphan.mount);
    char gone[VFS_PATH_MAX];
    assert(vfs_path_getcwd(child.mount->ns,directory,&child,gone,sizeof(gone))==-ENOENT);
    vfs_path_put(&nested);vfs_path_put(&child);
    vfs_path_put(&file);
}
static void held_permissions(struct vfs_namespace *ns,const struct vfs_path *root,
                                struct tmpfs_super *fs,const struct vfs_path *file,
                                const struct vfs_path *directory)
{
    static struct task actor;
    actor=(struct task){.uid=42,.gid=42,.fsuid=1000,.fsgid=2000};
    struct reliefos_permissions mode={0700,1000,2000};
    assert(!vfs_path_permissions(file,&mode,true));
    assert(!fs_permissions_check_path(&actor,file,FS_ACCESS_READ|FS_ACCESS_WRITE,false));
    assert(fs_permissions_check_path(&actor,file,FS_ACCESS_READ,true)==-EACCES);
    mode.mode=0640;assert(!vfs_path_permissions(file,&mode,true));actor.fsuid=3000;
    assert(!fs_permissions_check_path(&actor,file,FS_ACCESS_READ,false));
    assert(fs_permissions_check_path(&actor,file,FS_ACCESS_WRITE,false)==-EACCES);
    assert(fs_permissions_chmod_path(&actor,file,0600)==-EPERM);
    actor.fsuid=1000;assert(!fs_permissions_chmod_path(&actor,file,0644));
    assert(!vfs_path_permissions(file,&mode,false) && mode.mode==0644 && mode.uid==1000);
    assert(fs_permissions_chown_path(&actor,file,4000,UINT32_MAX)==-EPERM);
    actor.cap_effective=1ULL<<CAP_CHOWN;
    assert(!fs_permissions_chown_path(&actor,file,4000,5000));
    assert(!vfs_path_permissions(file,&mode,false) && mode.uid==4000 && mode.gid==5000);
    mode=(struct reliefos_permissions){0640,1000,2000};assert(!vfs_path_permissions(file,&mode,true));
    actor=(struct task){.fsuid=0,.fsgid=0};
    assert(fs_permissions_check_path(&actor,file,FS_ACCESS_READ,false)==-EACCES);
    actor.cap_effective=1ULL<<CAP_DAC_OVERRIDE;
    assert(!fs_permissions_check_path(&actor,file,FS_ACCESS_READ,false));
    assert(fs_permissions_check_path(&actor,file,FS_ACCESS_EXEC,false)==-EACCES);
    mode.mode=0700;assert(!vfs_path_permissions(file,&mode,true));
    assert(!vfs_path_remount(root,MS_NOEXEC));
    assert(fs_permissions_check_path(&actor,file,FS_ACCESS_EXEC,false)==-EACCES);
    assert(!fs_permissions_check_path(&actor,directory,FS_ACCESS_EXEC,false));
    assert(!vfs_path_remount(root,MS_RDONLY));
    assert(fs_permissions_check_path(&actor,file,FS_ACCESS_WRITE,false)==-EROFS);
    assert(fs_permissions_chmod_path(&actor,file,0600)==-EROFS);
    assert(!vfs_path_remount(root,0));
    struct reliefos_permissions private={0700,1000,1000};
    assert(!vfs_path_permissions(directory,&private,true));
    actor=(struct task){.fsuid=3000,.fsgid=3000};
    struct vfs_lookup_policy policy={.flags=VFS_LOOKUP_FOLLOW,.search=search_held_directory,.context=&actor};
    struct vfs_lookup_result denied={0};
    assert(vfs_path_resolve(ns,root,root,"mnt/../",&policy,&denied)==-EACCES);
    assert(!denied.path.mount && !denied.path.dentry);
    private.mode=0755;assert(!vfs_path_permissions(directory,&private,true));
    (void)fs;
    puts("PASS held-inode access: fsuid/real IDs, groups, explicit capabilities, readonly/noexec and search before dot-dot");
}

static void held_task_paths(struct vfs_namespace *ns,const struct vfs_path *root,
                               const struct vfs_path *old_dir,const struct vfs_path *old_file)
{
    static struct task directory_actor;
    directory_actor=(struct task){.cap_effective=UINT64_MAX};
    vfs_path_get(root,&directory_actor.fs_paths.root);
    vfs_path_get(old_dir,&directory_actor.fs_paths.cwd);
    directory_actor.files[0]=(struct task_file){.used=1,.node=*vfs_path_node(old_dir)};
    task_file_bind_path(&directory_actor.files[0],old_dir);
    strcpy(directory_actor.files[0].path,"/stale/name");
    char name[]="/mnt",buffer[VFS_PATH_MAX];
    lookup_user_base=(uintptr_t)buffer;lookup_user_bytes=sizeof(buffer);
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_GETCWD,(uintptr_t)buffer,sizeof(buffer))==5);
    assert(!strcmp(buffer,"/mnt"));
    lookup_user_base=(uintptr_t)name;lookup_user_bytes=sizeof(name);
    assert(!syscall_directory(ns,&directory_actor,LINUX_SYS_CHDIR,(uintptr_t)name,0));
    assert(vfs_path_node(&directory_actor.fs_paths.cwd)->volume_id==2);
    lookup_user_base=(uintptr_t)buffer;lookup_user_bytes=sizeof(buffer);
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_GETCWD,(uintptr_t)buffer,sizeof(buffer))==5);
    assert(!strcmp(buffer,"/mnt"));
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_GETCWD,(uintptr_t)buffer,2)==-ERANGE);
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_GETCWD,0,sizeof(buffer))==-EFAULT);
    assert(!syscall_directory(ns,&directory_actor,LINUX_SYS_FCHDIR,3,0));
    assert(vfs_path_equal(&directory_actor.fs_paths.cwd,old_dir));
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_FCHDIR,99,0)==-EBADF);
    directory_actor.cap_effective=0;
    lookup_user_base=(uintptr_t)name;lookup_user_bytes=sizeof(name);
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_CHROOT,(uintptr_t)name,0)==-EPERM);
    assert(vfs_path_equal(&directory_actor.fs_paths.root,root));
    directory_actor.cap_effective=UINT64_MAX;
    assert(!syscall_directory(ns,&directory_actor,LINUX_SYS_CHROOT,(uintptr_t)name,0));
    assert(vfs_path_node(&directory_actor.fs_paths.root)->volume_id==2);
    assert(vfs_path_equal(&directory_actor.fs_paths.cwd,old_dir));
    lookup_user_base=(uintptr_t)buffer;lookup_user_bytes=sizeof(buffer);
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_GETCWD,(uintptr_t)buffer,sizeof(buffer))==18);
    assert(!strcmp(buffer,"(unreachable)/mnt"));
    vfs_path_put(&directory_actor.files[0].path_ref);sched_task_fs_release(&directory_actor);

    directory_actor=(struct task){.euid=1000,.fsuid=1000,.fsgid=1000};
    assert(!user_namespace_create(&directory_actor,&directory_actor.user_ns));
    vfs_path_get(root,&directory_actor.fs_paths.root);
    vfs_path_get(old_dir,&directory_actor.fs_paths.cwd);
    lookup_user_base=(uintptr_t)name;lookup_user_bytes=sizeof(name);
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_CHROOT,(uintptr_t)name,0)==-EPERM);
    assert(vfs_path_equal(&directory_actor.fs_paths.root,root));
    directory_actor.cap_effective=1ULL<<CAP_SYS_CHROOT;
    assert(!task_ns_capable(&directory_actor,NULL,CAP_SYS_CHROOT));
    struct vfs_path chroot_target={0};
    assert(!vfs_path_lookup(ns,root,root,name,VFS_LOOKUP_FOLLOW,&chroot_target));
    struct reliefos_permissions original,nonsearchable={0600,1000,1000};
    assert(!vfs_path_permissions(&chroot_target,&original,false));
    assert(!vfs_path_permissions(&chroot_target,&nonsearchable,true));
    assert(syscall_directory(ns,&directory_actor,LINUX_SYS_CHROOT,(uintptr_t)name,0)==-EACCES);
    assert(vfs_path_equal(&directory_actor.fs_paths.root,root));
    assert(vfs_path_equal(&directory_actor.fs_paths.cwd,old_dir));
    assert(!vfs_path_permissions(&chroot_target,&original,true));
    assert(!syscall_directory(ns,&directory_actor,LINUX_SYS_CHROOT,(uintptr_t)name,0));
    assert(vfs_path_equal(&directory_actor.fs_paths.root,&chroot_target));
    assert(vfs_path_equal(&directory_actor.fs_paths.cwd,old_dir));
    vfs_path_put(&chroot_target);sched_task_fs_release(&directory_actor);
    user_namespace_put(directory_actor.user_ns);directory_actor.user_ns=NULL;
    puts("PASS directory syscalls: actual overmount/cwd/root, stale dirfd names, search and scoped chroot, Linux raw getcwd size and user writes");
    static struct task actor;
    actor=(struct task){.pid=902,.cap_effective=UINT64_MAX};
    actor.limits.fsize=(struct linux_rlimit64){LINUX_RLIM_INFINITY,LINUX_RLIM_INFINITY};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(old_dir,&actor.fs_paths.cwd);
    actor.files[0]=(struct task_file){.used=1,.node=*vfs_path_node(old_dir)};
    strcpy(actor.files[0].path,"/deliberately/stale");
    task_file_bind_path(&actor.files[0],old_dir);
    actor.files[1]=(struct task_file){.used=1,.node=*vfs_path_node(old_file)};
    task_file_bind_path(&actor.files[1],old_file);
    char size_name[]="old";
    lookup_user_base=(uintptr_t)size_name;lookup_user_bytes=sizeof(size_name);
    assert(!syscall_truncate_object(ns,&actor,LINUX_SYS_TRUNCATE,(uintptr_t)size_name,5));
    struct linux_stat_abi resized;assert(!vfs_path_stat(old_file,&resized) && resized.st_size==5);
    assert(!storage_inode_deny_write(old_file->dentry->backend_pin));
    assert(syscall_truncate_object(ns,&actor,LINUX_SYS_TRUNCATE,(uintptr_t)size_name,1)==-ETXTBSY);
    storage_inode_allow_write(old_file->dentry->backend_pin);
    assert(!vfs_path_stat(old_file,&resized) && resized.st_size==5);
    /* Actual entry admission is covered by the descriptor suite. Supply its
     * stable OFD boundary here while the same numeric fd now names a directory;
     * the real truncation caller must still select the admitted file. */
    struct task_file admitted=actor.files[1];admitted.flags=LINUX_O_RDWR;
    actor.files[1]=(struct task_file){.used=1,.node=*vfs_path_node(old_dir)};
    task_file_bind_path(&actor.files[1],old_dir);
    actor.syscall_fd=4;actor.syscall_file=&admitted;
    assert(!syscall_truncate_object(ns,&actor,LINUX_SYS_FTRUNCATE,4,7));
    assert(!vfs_path_stat(old_file,&resized) && resized.st_size==7);
    assert(!syscall_fallocate_object(&actor,4,0,7,17));
    assert(!vfs_path_stat(old_file,&resized) && resized.st_size==24);
    actor.limits.fsize.rlim_cur=24;
    assert(syscall_truncate_object(ns,&actor,LINUX_SYS_FTRUNCATE,4,25)==-EFBIG && file_size_signals==1);
    assert(syscall_fallocate_object(&actor,4,0,24,1)==-EFBIG && file_size_signals==2);
    assert(!syscall_fallocate_object(&actor,4,1,32,8) && file_size_signals==2);
    assert(!vfs_path_stat(old_file,&resized) && resized.st_size==24);
    actor.limits.fsize.rlim_cur=0;
    assert(!syscall_truncate_object(ns,&actor,LINUX_SYS_FTRUNCATE,4,0));
    assert(syscall_truncate_object(ns,&actor,LINUX_SYS_FTRUNCATE,4,1)==-EFBIG && file_size_signals==3);
    actor.limits.fsize.rlim_cur=LINUX_RLIM_INFINITY;
    assert(!syscall_truncate_object(ns,&actor,LINUX_SYS_FTRUNCATE,4,24));
    assert(!syscall_sync_object(ns,&actor,LINUX_SYS_FSYNC,4));
    assert(!syscall_sync_object(ns,&actor,LINUX_SYS_FDATASYNC,4));
    assert(!syscall_sync_object(ns,&actor,LINUX_SYS_SYNCFS,4));
    assert(syscall_fallocate_object(&actor,4,0,INT64_MAX,1)==-EFBIG);
    admitted.flags=TASK_FILE_FLAG_PATH;
    assert(syscall_fallocate_object(&actor,4,0,0,1)==-EBADF);
    assert(syscall_sync_object(ns,&actor,LINUX_SYS_FSYNC,4)==-EBADF);
    /* Linux syncfs accepts O_PATH; it operates on the backing superblock. */
    assert(!syscall_sync_object(ns,&actor,LINUX_SYS_SYNCFS,4));
    admitted.flags=LINUX_O_RDWR;
    const struct vfs_backend_ops *sync_native=old_file->mount->ops;
    struct vfs_backend_ops sync_failure=*sync_native;sync_failure.sync=failed_inode_sync;
    sync_expected=*vfs_path_node(old_file);old_file->mount->ops=&sync_failure;
    assert(syscall_sync_object(ns,&actor,LINUX_SYS_FSYNC,4)==-EIO);
    assert(syscall_sync_object(ns,&actor,LINUX_SYS_FDATASYNC,4)==-EIO);
    assert(syscall_sync_object(ns,&actor,LINUX_SYS_SYNCFS,4)==-EIO && sync_errors==3);
    old_file->mount->ops=sync_native;
    actor.syscall_file=NULL;vfs_path_put(&actor.files[1].path_ref);actor.files[1]=admitted;
    struct trap_frame exec_frame={.rax=LINUX_SYS_EXECVE,.rdi=0x10000};
    struct storage_inode_ref *temporary_guard=NULL;
    task_lookup_scope_begin(&actor,&exec_frame);
    assert(!task_lookup_exec_guard(&actor,old_file,&temporary_guard) && !temporary_guard);
    assert(storage_inode_write_get(old_file->dentry->backend_pin)==-ETXTBSY);
    uint32_t guarded_write=0;
    assert(vfs_path_write(old_file,0,"X",1,&guarded_write)==-ETXTBSY && !guarded_write);
    task_lookup_scope_begin(&actor,&exec_frame);
    assert(!task_lookup_exec_guard(&actor,old_file,&temporary_guard) && !temporary_guard);
    assert(((struct storage_inode_ref *)old_file->dentry->backend_pin)->write_count==-1);
    task_lookup_scope_cancel(&actor);
    assert(!storage_inode_write_get(old_file->dentry->backend_pin));
    task_lookup_scope_begin(&actor,&exec_frame);
    assert(task_lookup_exec_guard(&actor,old_file,&temporary_guard)==-ETXTBSY && !temporary_guard);
    task_lookup_scope_cancel(&actor);storage_inode_write_put(old_file->dentry->backend_pin);
    assert(!task_lookup_exec_guard(&actor,old_file,&temporary_guard) && temporary_guard);
    storage_inode_allow_write(temporary_guard);assert(!storage_inode_put(temporary_guard));
    uint32_t restored=0;
    assert(!vfs_path_truncate(old_file,9));
    assert(!vfs_path_write(old_file,0,"old inode",9,&restored) && restored==9);
    char directory_name[]=".";
    lookup_user_base=(uintptr_t)directory_name;lookup_user_bytes=sizeof(directory_name);
    assert(syscall_truncate_object(ns,&actor,LINUX_SYS_TRUNCATE,(uintptr_t)directory_name,0)==-EISDIR);
    char target[]="original-target";
    lookup_user_base=(uintptr_t)target;lookup_user_bytes=sizeof(target);
    struct trap_frame payload_frame={.rax=LINUX_SYS_SYMLINKAT,.rdi=(uintptr_t)target,.rsi=3,.rdx=0x1234};
    struct task_user_text payload={0};
    task_lookup_scope_begin(&actor,&payload_frame);
    assert(!task_lookup_user_text(&actor,(uintptr_t)target,VFS_PATH_MAX,false,&payload));
    assert(!payload.allocation && !strcmp(payload.text,"original-target"));
    strcpy(target,"changed");lookup_user_base=lookup_user_bytes=0;
    task_lookup_scope_begin(&actor,&payload_frame);
    assert(!task_lookup_user_text(&actor,(uintptr_t)target,VFS_PATH_MAX,false,&payload));
    assert(!payload.allocation && !strcmp(payload.text,"original-target"));
    task_lookup_scope_cancel(&actor);
    struct vfs_path socket_path={0};
    assert(!syscall_unix_path(ns,&actor,"retry-peer",0777,&socket_path));
    const uint64_t address_calls[]={LINUX_SYS_SENDTO,LINUX_SYS_SENDMSG,LINUX_SYS_SENDMMSG};
    for(unsigned call=0;call<3;++call) {
        struct sockaddr_un address={.sun_family=AF_UNIX};strcpy(address.sun_path,"retry-peer");
        struct trap_frame address_frame={.rax=address_calls[call],.rdi=9,.rsi=(uintptr_t)&address};
        lookup_user_base=(uintptr_t)&address;lookup_user_bytes=sizeof(address);
        task_lookup_scope_begin(&actor,&address_frame);
        struct unix_address initial={0},resumed={0};
        assert(!syscall_unix_address(ns,&actor,(uintptr_t)&address,sizeof(address),UNIX_PATH_LOOKUP,&initial));
        strcpy(address.sun_path,"now-missing");
        vfs_path_put(&actor.fs_paths.cwd);vfs_path_get(root,&actor.fs_paths.cwd);
        task_lookup_scope_begin(&actor,&address_frame);
        assert(!syscall_unix_address(ns,&actor,(uintptr_t)&address,sizeof(address),UNIX_PATH_LOOKUP,&resumed));
        assert(vfs_path_same_inode(&initial.object,&resumed.object) &&
            vfs_path_same_inode(&socket_path,&resumed.object));
        vfs_path_put(&initial.object);vfs_path_put(&resumed.object);task_lookup_scope_cancel(&actor);
        vfs_path_put(&actor.fs_paths.cwd);vfs_path_get(old_dir,&actor.fs_paths.cwd);
    }
    assert(!vfs_path_remove(ns,&socket_path,false));vfs_path_put(&socket_path);
    assert(!task_lookup_user_text(&actor,0,32,true,&payload) && payload.allocation && !payload.text[0]);
    kernel_free(payload.allocation);
    assert(task_lookup_user_text(&actor,0,32,false,&payload)==-EFAULT && !payload.text && !payload.allocation);
    struct reliefos_permissions original_parent;
    assert(!vfs_path_permissions(old_dir,&original_parent,false));
    struct reliefos_permissions sgid_parent={02775,0,97};
    assert(!vfs_path_permissions(old_dir,&sgid_parent,true));
    uint32_t original_umask=*sched_task_umask(&actor);*sched_task_umask(&actor)=0027;
    actor.fsgid=37;actor.cap_effective=0;
    char create_name[32]="via-held-dir";
    lookup_user_base=(uintptr_t)create_name;lookup_user_bytes=sizeof(create_name);
    assert(!syscall_create_object(ns,&actor,3,(uintptr_t)create_name,LINUX_S_IFDIR,0777,NULL));
    struct vfs_path made={0};
    assert(!vfs_path_lookup_child(old_dir,"via-held-dir",&made));
    assert(!vfs_path_stat(&made,&resized) && (resized.st_mode&07777)==02750 && resized.st_uid==0 && resized.st_gid==97);
    char device_name[32]="zero-device";
    lookup_user_base=(uintptr_t)device_name;lookup_user_bytes=sizeof(device_name);
    assert(!syscall_mknod_object(ns,&actor,3,(uintptr_t)device_name,LINUX_S_IFCHR|0666,0));
    struct vfs_path device={0};
    assert(!vfs_path_lookup_child(old_dir,device_name,&device));
    assert(!vfs_path_stat(&device,&resized) && resized.st_mode==(LINUX_S_IFCHR|0640) &&
           resized.st_uid==0 && resized.st_gid==97 && !resized.st_rdev);
    assert(syscall_mknod_object(ns,&actor,3,(uintptr_t)device_name,LINUX_S_IFCHR|0666,0)==-EEXIST);
    assert(!vfs_path_remove(ns,&device,false));vfs_path_put(&device);
    strcpy(device_name,"wide-char");
    assert(syscall_mknod_object(ns,&actor,3,(uintptr_t)device_name,LINUX_S_IFCHR|0666,0xabcabcde)==-EPERM);
    assert(vfs_path_lookup_child(old_dir,device_name,&device)==-ENOENT);
    strcpy(device_name,"zero-block");
    assert(syscall_mknod_object(ns,&actor,3,(uintptr_t)device_name,LINUX_S_IFBLK|0666,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_MKNOD;
    const uint32_t device_types[]={LINUX_S_IFCHR,LINUX_S_IFBLK};
    const char *device_names[]={"wide-char","wide-block"};
    for(unsigned i=0;i<2;++i) {
        strcpy(device_name,device_names[i]);
        assert(!syscall_mknod_object(ns,&actor,3,(uintptr_t)device_name,device_types[i]|0666,0xabcabcde));
        assert(!vfs_path_lookup_child(old_dir,device_name,&device));
        assert(!vfs_path_stat(&device,&resized) && resized.st_mode==(device_types[i]|0640) &&
               resized.st_uid==0 && resized.st_gid==97 && resized.st_rdev==0xabcabcde);
        assert((vfs_path_node(&device)->flags&(STORAGE_NODE_FLAG_DEV_NODE|STORAGE_NODE_FLAG_RDEV))==
               (STORAGE_NODE_FLAG_DEV_NODE|STORAGE_NODE_FLAG_RDEV));
        assert(!vfs_path_remove(ns,&device,false));vfs_path_put(&device);
    }
    strcpy(device_name,"invalid-type");
    assert(syscall_mknod_object(ns,&actor,3,(uintptr_t)device_name,LINUX_S_IFDIR|0755,0)==-EPERM);
    assert(syscall_mknod_object(ns,&actor,3,(uintptr_t)device_name,LINUX_S_IFLNK|0777,0)==-EINVAL);
    actor.cap_effective=0;
    struct {char old[32],name[32];} rename_names={"via-held-dir","renamed-held-dir"};
    lookup_user_base=(uintptr_t)&rename_names;lookup_user_bytes=sizeof(rename_names);
    assert(!syscall_rename_object(ns,&actor,3,(uintptr_t)rename_names.old,3,(uintptr_t)rename_names.name,0));
    assert(!strcmp(vfs_path_name(&made),"renamed-held-dir"));
    assert(!syscall_rename_object(ns,&actor,3,(uintptr_t)rename_names.name,3,(uintptr_t)rename_names.old,0));
    assert(!strcmp(vfs_path_name(&made),"via-held-dir"));
    lookup_user_base=(uintptr_t)create_name;lookup_user_bytes=sizeof(create_name);
    actor.fsuid=2000;
    assert(syscall_create_object(ns,&actor,3,(uintptr_t)create_name,LINUX_S_IFDIR,0777,NULL)==-EEXIST);
    strcpy(create_name,"denied");
    assert(syscall_create_object(ns,&actor,3,(uintptr_t)create_name,LINUX_S_IFDIR,0777,NULL)==-EACCES);
    actor.fsuid=0;actor.cap_effective=UINT64_MAX;
    struct {char source[16],destination[32];} link_names={"old","caller-hardlink"};
    lookup_user_base=(uintptr_t)&link_names;lookup_user_bytes=sizeof(link_names);
    assert(!syscall_link_object(ns,&actor,3,(uintptr_t)link_names.source,3,(uintptr_t)link_names.destination,0));
    struct vfs_path caller_alias={0};assert(!vfs_path_lookup_child(old_dir,link_names.destination,&caller_alias));
    assert(vfs_path_same_inode(&caller_alias,old_file));
    assert(!syscall_remove_object(ns,&actor,3,(uintptr_t)link_names.destination,false));vfs_path_put(&caller_alias);
    link_names.source[0]=0;actor.cap_effective=0;
    assert(syscall_link_object(ns,&actor,4,(uintptr_t)link_names.source,3,(uintptr_t)link_names.destination,LINUX_AT_EMPTY_PATH)==-ENOENT);
    actor.cap_effective=1ULL<<CAP_DAC_READ_SEARCH;
    assert(!syscall_link_object(ns,&actor,4,(uintptr_t)link_names.source,3,(uintptr_t)link_names.destination,LINUX_AT_EMPTY_PATH));
    actor.cap_effective=UINT64_MAX;
    assert(!syscall_remove_object(ns,&actor,3,(uintptr_t)link_names.destination,false));
    struct {char target[8],name[32];} link_text={"old","via-held-link"};
    lookup_user_base=(uintptr_t)&link_text;lookup_user_bytes=sizeof(link_text);
    assert(!syscall_symlink_object(ns,&actor,(uintptr_t)link_text.target,3,(uintptr_t)link_text.name));
    struct vfs_path made_link={0};
    assert(!vfs_path_lookup_child(old_dir,link_text.name,&made_link));
    char link_bytes[8];size_t link_size=0;
    assert(!vfs_path_readlink(&made_link,link_bytes,sizeof(link_bytes),&link_size) && link_size==3 && !memcmp(link_bytes,"old",3));
    assert(!syscall_remove_object(ns,&actor,3,(uintptr_t)link_text.name,false));
    assert(!vfs_path_stat(&made_link,&resized) && !resized.st_nlink);vfs_path_put(&made_link);
    lookup_user_base=(uintptr_t)create_name;lookup_user_bytes=sizeof(create_name);
    strcpy(create_name,"via-held-dir");
    struct vfs_path child={0};struct reliefos_permissions child_mode={0640,0,0};
    assert(!vfs_path_new_file(&made,"payload",&child_mode,&child));
    assert(syscall_remove_object(ns,&actor,3,(uintptr_t)create_name,true)==-ENOTEMPTY);
    assert(syscall_remove_object(ns,&actor,3,(uintptr_t)create_name,false)==-EISDIR);
    assert(!vfs_path_remove(ns,&child,false));vfs_path_put(&child);
    struct reliefos_permissions sticky_parent=sgid_parent;sticky_parent.mode|=01000;
    assert(!vfs_path_permissions(old_dir,&sticky_parent,true));
    actor.fsuid=2000;actor.fsgid=97;actor.cap_effective=0;
    assert(syscall_remove_object(ns,&actor,3,(uintptr_t)create_name,true)==-EPERM);
    actor.cap_effective=1ULL<<CAP_FOWNER;
    assert(!syscall_remove_object(ns,&actor,3,(uintptr_t)create_name,true));
    assert(!vfs_path_stat(&made,&resized) && !resized.st_nlink);vfs_path_put(&made);
    actor.fsuid=0;actor.cap_effective=UINT64_MAX;
    actor.fsgid=0;*sched_task_umask(&actor)=original_umask;
    assert(!vfs_path_permissions(old_dir,&original_parent,true));
    struct sockaddr_un socket_address={.sun_family=AF_UNIX};
    strcpy(socket_address.sun_path,"held-endpoint");
    lookup_user_base=(uintptr_t)&socket_address;lookup_user_bytes=sizeof(socket_address);
    struct unix_address bound={0},peer={0},rebound={0};
    *sched_task_umask(&actor)=0027;
    assert(!syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,sizeof(socket_address),0666,&bound));
    *sched_task_umask(&actor)=original_umask;
    assert(!strcmp(bound.path,"held-endpoint") && bound.length==14);
    assert(!vfs_path_stat(&bound.object,&resized) && resized.st_mode==(LINUX_S_IFSOCK|0640));
    assert(syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,sizeof(socket_address),0777,&peer)==-EADDRINUSE);
    assert(!syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,sizeof(socket_address),UNIX_PATH_LOOKUP,&peer));
    assert(vfs_path_same_inode(&bound.object,&peer.object));vfs_path_put(&peer.object);
    struct tmpfs_super *memory=g_volumes[vfs_path_node(old_dir)->volume_id].tmpfs;
    assert(!tmpfs_link_child(memory,vfs_path_node(&bound.object)->first_cluster,
        vfs_path_node(old_dir)->first_cluster,"endpoint-alias"));
    strcpy(socket_address.sun_path,"endpoint-alias");
    assert(!syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,sizeof(socket_address),UNIX_PATH_LOOKUP,&peer));
    assert(!vfs_path_equal(&bound.object,&peer.object) && vfs_path_same_inode(&bound.object,&peer.object));
    assert(!vfs_path_remove(ns,&peer.object,false));vfs_path_put(&peer.object);
    assert(!vfs_path_remove(ns,&bound.object,false));
    assert(!vfs_path_stat(&bound.object,&resized) && !resized.st_nlink);
    strcpy(socket_address.sun_path,"held-endpoint");
    assert(syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,sizeof(socket_address),UNIX_PATH_LOOKUP,&peer)==-ENOENT);
    assert(!syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,sizeof(socket_address),0777,&rebound));
    assert(!vfs_path_same_inode(&bound.object,&rebound.object));
    struct reliefos_permissions denied_socket={0000,0,0};
    assert(!vfs_path_permissions(&rebound.object,&denied_socket,true));actor.cap_effective=0;
    assert(syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,sizeof(socket_address),UNIX_PATH_LOOKUP,&peer)==-EACCES);
    actor.cap_effective=UINT64_MAX;
    assert(!vfs_path_remove(ns,&rebound.object,false));vfs_path_put(&rebound.object);vfs_path_put(&bound.object);
    socket_address.sun_path[0]=0;socket_address.sun_path[1]='A';socket_address.sun_path[2]=0;socket_address.sun_path[3]='B';
    struct trap_frame address_frame={.rax=__NR_connect,.rdi=3,.rsi=(uintptr_t)&socket_address,.rdx=6};
    task_lookup_scope_begin(&actor,&address_frame);
    assert(!syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,6,UNIX_PATH_LOOKUP,&peer));
    assert(peer.length==4 && !memcmp(peer.path,"\0A\0B",4) && !peer.object.mount);
    memset(&socket_address,0,sizeof(socket_address));lookup_user_base=lookup_user_bytes=0;
    task_lookup_scope_begin(&actor,&address_frame);
    assert(!syscall_unix_address(ns,&actor,(uintptr_t)&socket_address,6,UNIX_PATH_LOOKUP,&peer));
    assert(peer.length==4 && !memcmp(peer.path,"\0A\0B",4));task_lookup_scope_cancel(&actor);
    struct vfs_lookup_result found={0};
    assert(!resolve_kernel_object_at_flags(ns,&actor,3,"old",false,false,VFS_LOOKUP_FOLLOW,&found));
    assert(vfs_path_equal(&found.path,old_file));vfs_path_put(&found.path);
    assert(!resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"old",false,false,VFS_LOOKUP_FOLLOW,&found));
    assert(vfs_path_equal(&found.path,old_file));vfs_path_put(&found.path);
    assert(resolve_kernel_object_at_flags(ns,&actor,3,"new",false,false,0,&found)==-ENOENT);
    assert(!found.path.mount);
    assert(!resolve_kernel_object_at_flags(ns,&actor,-999,"/mnt/new",false,false,0,&found));
    assert(vfs_path_node(&found.path)->volume_id==2);vfs_path_put(&found.path);
    assert(resolve_kernel_object_at_flags(ns,&actor,999,"old",false,false,0,&found)==-EBADF);
    assert(resolve_kernel_object_at_flags(ns,&actor,4,"old",false,false,0,&found)==-ENOTDIR);
    actor.files[2]=(struct task_file){.used=1,.flags=TASK_FILE_FLAG_PIPE,
        .node={.type=RELIEFOS_FS_TYPE_FIFO}};
    assert(resolve_kernel_object_at_flags(ns,&actor,5,"child",false,false,0,&found)==-ENOTDIR);
    actor.files[2]=(struct task_file){0};
    assert(resolve_kernel_object_at_flags(ns,&actor,3,"",false,false,0,&found)==-ENOENT);
    assert(!resolve_kernel_object_at_flags(ns,&actor,3,"",true,false,0,&found));
    assert(vfs_path_equal(&found.path,old_dir));vfs_path_put(&found.path);
    assert(!resolve_kernel_object_at_flags(ns,&actor,4,"",true,false,0,&found));
    assert(vfs_path_equal(&found.path,old_file));vfs_path_put(&found.path);
    assert(!resolve_kernel_object_at_flags(ns,&actor,3,"missing/",false,false,VFS_LOOKUP_PARENT,&found));
    assert(vfs_path_equal(&found.path,old_dir) && !strcmp(found.last,"missing") && found.trailing);
    vfs_path_put(&found.path);
    struct trap_frame retry={.rax=LINUX_SYS_OPENAT,.rdi=3,.rsi=0x1234};
    task_lookup_scope_begin(&actor,&retry);
    const struct vfs_backend_ops *native=old_dir->mount->ops;
    struct vfs_backend_ops waiting=*native;waiting.lookup=lookup_with_wait;
    /* This wrapper injects a backend I/O wait on every selected lookup. Warm
     * name hits would correctly avoid that I/O, so explicitly test misses. */
    waiting.lookup_generation=NULL;old_dir->mount->ops=&waiting;
    lookup_should_wait=true;
    char original_name[]="old";
    assert(resolve_kernel_object_at_flags(ns,&actor,3,original_name,false,false,VFS_LOOKUP_FOLLOW,&found)==-EAGAIN);
    assert(!found.path.mount);
    struct vfs_path replacement={0};
    assert(!vfs_path_lookup(ns,root,root,"/mnt",0,&replacement));
    task_file_bind_path(&actor.files[0],&replacement);
    vfs_path_put(&actor.fs_paths.cwd);vfs_path_get(&replacement,&actor.fs_paths.cwd);
    strcpy(original_name,"new");
    task_lookup_scope_begin(&actor,&retry);
    assert(!resolve_kernel_object_at_flags(ns,&actor,3,original_name,false,false,VFS_LOOKUP_FOLLOW,&found));
    assert(vfs_path_equal(&found.path,old_file));vfs_path_put(&found.path);
    task_lookup_scope_cancel(&actor);
    assert(!actor.lookup_scope.armed);
    task_file_bind_path(&actor.files[0],old_dir);
    vfs_path_put(&actor.fs_paths.cwd);vfs_path_get(old_dir,&actor.fs_paths.cwd);
    char user_name[]="old";lookup_user_base=(uintptr_t)user_name;lookup_user_bytes=sizeof(user_name);
    retry.rsi=(uintptr_t)user_name;task_lookup_scope_begin(&actor,&retry);lookup_should_wait=true;
    assert(resolve_user_object_at_flags(ns,&actor,3,retry.rsi,false,false,VFS_LOOKUP_FOLLOW,&found)==-EAGAIN);
    task_file_bind_path(&actor.files[0],&replacement);
    strcpy(user_name,"new");lookup_user_bytes=0; /* Simulated unmap after getname. */
    task_lookup_scope_begin(&actor,&retry);
    assert(!resolve_user_object_at_flags(ns,&actor,3,retry.rsi,false,false,VFS_LOOKUP_FOLLOW,&found));
    assert(vfs_path_equal(&found.path,old_file));vfs_path_put(&found.path);task_lookup_scope_cancel(&actor);
    task_file_bind_path(&actor.files[0],old_dir);
    char absolute_name[]="/mnt/new";lookup_user_base=(uintptr_t)absolute_name;lookup_user_bytes=sizeof(absolute_name);
    retry.rdi=(uint64_t)(int64_t)LINUX_AT_FDCWD;retry.rsi=(uintptr_t)absolute_name;
    task_lookup_scope_begin(&actor,&retry);lookup_should_wait=true;
    assert(resolve_user_object_at_flags(ns,&actor,LINUX_AT_FDCWD,retry.rsi,false,false,0,&found)==-EAGAIN);
    vfs_path_put(&actor.fs_paths.root);vfs_path_get(old_dir,&actor.fs_paths.root);lookup_user_bytes=0;
    task_lookup_scope_begin(&actor,&retry);
    assert(!resolve_user_object_at_flags(ns,&actor,LINUX_AT_FDCWD,retry.rsi,false,false,0,&found));
    assert(vfs_path_node(&found.path)->volume_id==2);vfs_path_put(&found.path);task_lookup_scope_cancel(&actor);
    vfs_path_put(&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.root);
    old_dir->mount->ops=native;
    retry.rdi=3;retry.rsi=0x1234;task_lookup_scope_begin(&actor,&retry);
    uint64_t before_scope=old_dir->mount->references;
    for(unsigned i=0;i<7;++i) {
        assert(!resolve_kernel_object_at_flags(ns,&actor,3,"old",false,false,0,&found));
        assert(vfs_path_equal(&found.path,old_file));vfs_path_put(&found.path);
    }
    assert(actor.lookup_scope.extra);task_lookup_scope_cancel(&actor);
    assert(!actor.lookup_scope.extra && old_dir->mount->references==before_scope);
    task_lookup_scope_begin(&actor,&retry);
    for(unsigned i=0;i<2;++i) {
        assert(!resolve_kernel_object_at_flags(ns,&actor,3,"old",false,false,0,&found));vfs_path_put(&found.path);
    }
    test_fail_heap_after=0;
    assert(resolve_kernel_object_at_flags(ns,&actor,3,"old",false,false,0,&found)==-ENOMEM);
    test_fail_heap_after=-1;assert(!found.path.mount);task_lookup_scope_cancel(&actor);
    assert(old_dir->mount->references==before_scope);
    task_lookup_scope_begin(&actor,&retry);
    assert(!resolve_kernel_object_at_flags(ns,&actor,3,"old",false,false,0,&found));vfs_path_put(&found.path);
    ++retry.rsi;task_lookup_scope_begin(&actor,&retry);assert(!actor.lookup_scope.paths[0].name);
    retry.rax=LINUX_SYS_READ;task_lookup_scope_begin(&actor,&retry);assert(!actor.lookup_scope.armed);
    const struct vfs_backend_ops *upper_native=replacement.mount->ops;
    struct vfs_backend_ops upper_wait=*upper_native;upper_wait.lookup=lookup_with_wait;
    upper_wait.lookup_generation=NULL; /* Force the injected native I/O path. */
    replacement.mount->ops=&upper_wait;
    retry=(struct trap_frame){.rax=LINUX_SYS_OPENAT,.rdi=(uint64_t)(int64_t)LINUX_AT_FDCWD,.rsi=0x5678};
    task_lookup_scope_begin(&actor,&retry);
    uint64_t upper_before=replacement.mount->references;lookup_should_wait=true;
    assert(resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/new",false,false,0,&found)==-EAGAIN);
    assert(replacement.mount->references==upper_before+1); /* In-progress directory stays pinned. */
    struct vfs_mount *cover=NULL;assert(!storage_create_vfs_mount(&g_volumes[0],NULL,&cover));
    assert(!vfs_mount_attach(ns,cover,&replacement));vfs_mount_put(cover);
    task_lookup_scope_begin(&actor,&retry);
    assert(!resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/new",false,false,0,&found));
    assert(vfs_path_node(&found.path)->volume_id==2);vfs_path_put(&found.path);
    /* A later permission/open callback may yield after lookup completed.
     * Retrying the syscall must still use that exact completed operand. */
    task_lookup_scope_begin(&actor,&retry);
    assert(!resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/new",false,false,0,&found));
    assert(vfs_path_node(&found.path)->volume_id==2);vfs_path_put(&found.path);task_lookup_scope_cancel(&actor);
    struct vfs_path cover_root={0};assert(!vfs_path_lookup(ns,root,root,"/mnt",0,&cover_root));
    assert(!vfs_mount_unmount(ns,&cover_root));vfs_path_put(&cover_root);
    assert(replacement.mount->references==upper_before);
    upper_wait.lookup=upper_native->lookup;upper_wait.readlink=readlink_with_wait;native_readlink=upper_native->readlink;
    task_lookup_scope_begin(&actor,&retry);readlink_waits=48;
    assert(resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/link",false,false,VFS_LOOKUP_FOLLOW,&found)==-EAGAIN);
    assert(replacement.mount->references==upper_before+2); /* Directory and exact symlink. */
    assert(!tmpfs_unlink(g_volumes[2].tmpfs,"/link",false));
    while(readlink_waits) {
        task_lookup_scope_begin(&actor,&retry);
        assert(resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/link",false,false,VFS_LOOKUP_FOLLOW,&found)==-EAGAIN);
    }
    task_lookup_scope_begin(&actor,&retry);
    assert(!resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/link",false,false,VFS_LOOKUP_FOLLOW,&found));
    assert(vfs_path_node(&found.path)->volume_id==2);vfs_path_put(&found.path);task_lookup_scope_cancel(&actor);
    assert(replacement.mount->references==upper_before);
    assert(!tmpfs_create(g_volumes[2].tmpfs,"/link",LINUX_S_IFLNK|0777,"new",NULL));
    task_lookup_scope_begin(&actor,&retry);readlink_waits=1;
    assert(resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/link",false,false,VFS_LOOKUP_FOLLOW,&found)==-EAGAIN);
    assert(replacement.mount->references==upper_before+2);
    task_lookup_scope_cancel(&actor);assert(replacement.mount->references==upper_before);readlink_waits=0;
    upper_wait.lookup=lookup_with_wait;upper_wait.readlink=upper_native->readlink;
    lookup_queued_task=&actor;
    assert(!register_block_device(&lookup_block_registration));
    for(unsigned changed_call=0;changed_call<2;++changed_call) {
        task_lookup_scope_begin(&actor,&retry);lookup_should_wait=true;
        assert(resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"/mnt/new",false,false,0,&found)==-EAGAIN);
        assert(lookup_waiters.count==1 && ahci_pending_command.active && storage_task_io_owner==actor.pid);
        if(changed_call){++retry.rsi;task_lookup_scope_begin(&actor,&retry);}
        else task_lookup_scope_cancel(&actor);
        assert(!lookup_waiters.count && !actor.waiting_queue && !ahci_pending_command.active && !storage_task_io_owner);
        assert(replacement.mount->references==upper_before);task_lookup_scope_cancel(&actor);
    }
    assert(!unregister_block_device(&lookup_block_registration));
    lookup_queued_task=NULL;
    replacement.mount->ops=upper_native;
    puts("PASS resumable walk: intermediate mount pinned across cover, removed symlink survives48 I/O waits, cancellation releases exact references");
    vfs_path_put(&replacement);
    assert(!resolve_kernel_object_at_flags(ns,&actor,3,"future",false,false,VFS_LOOKUP_FOLLOW|VFS_LOOKUP_MISSING,&found));
    assert(found.missing && !strcmp(found.last,"future") && vfs_path_equal(&found.path,old_dir));
    vfs_path_put(&found.path);
    assert(!resolve_kernel_object_at_flags(ns,&actor,-1,"/mnt/dangling",false,false,VFS_LOOKUP_FOLLOW|VFS_LOOKUP_MISSING,&found));
    assert(found.missing && !strcmp(found.last,"future") && vfs_path_node(&found.path)->volume_id==2);
    vfs_path_put(&found.path);
    assert(resolve_kernel_object_at_flags(ns,&actor,3,"future/child",false,false,VFS_LOOKUP_MISSING,&found)==-ENOENT);
    assert(!found.path.mount && !found.missing);
    assert(!resolve_kernel_object_at_flags(ns,&actor,-1,"/mnt",false,false,0,&found));
    vfs_path_put(&actor.fs_paths.root);actor.fs_paths.root=found.path;found.path=(struct vfs_path){0};
    assert(!resolve_kernel_object_at_flags(ns,&actor,-1,"/new",false,false,0,&found));
    assert(vfs_path_node(&found.path)->volume_id==2);vfs_path_put(&found.path);
    /* chroot alone preserves cwd, matching Linux even when it is outside root. */
    assert(!resolve_kernel_object_at_flags(ns,&actor,LINUX_AT_FDCWD,"old",false,false,0,&found));
    assert(vfs_path_equal(&found.path,old_file));vfs_path_put(&found.path);
    char cwd[VFS_PATH_MAX];
    assert(!vfs_path_getcwd(ns,&actor.fs_paths.root,&actor.fs_paths.cwd,cwd,sizeof(cwd)));
    assert(!strcmp(cwd,"(unreachable)/mnt"));
    assert(vfs_namespace_destroy(ns)==-EBUSY);
    vfs_path_put(&actor.files[0].path_ref);vfs_path_put(&actor.files[1].path_ref);
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    puts("PASS actual task object resolver: covered cwd/dirfd, stale display name, absolute badfd, empty path, creation parent and independent chroot");
}

static int initial_volume(void *context,struct vfs_mount **out)
{
    assert(!vfs_system_namespace());
    return storage_create_vfs_mount(context,NULL,out);
}

static int initial_devices(void *context,struct vfs_mount **out)
{
    (void)context;
    assert(!vfs_system_namespace());
    return devfs_create_vfs_mount(out);
}
/** @brief Verify that boot rollback releases graph-owned native inode pins.
 * @return None. Uses real managed native backends for the root and a child;
 * a later missing required target must preserve ENOENT and retire both slot
 * owners before returning, without leaving work for the deferred worker.
 */
static void initial_managed_rollback(void)
{
    struct storage_volume *root=&g_volumes[3],*child=&g_volumes[4];
    for(unsigned slot=3;slot<=4;++slot) {
        struct tmpfs_super *fs=NULL;assert(!g_volumes[slot].ready);
        assert(!tmpfs_new(slot,0,NULL,0,0,&fs));
        g_volumes[slot]=(struct storage_volume){.volume_id=slot,.kind=STORAGE_VOLUME_ANONYMOUS,
            .ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,
            .tmpfs=fs,.vfs_managed=true};
    }
    assert(!tmpfs_create(root->tmpfs,"/child",LINUX_S_IFDIR|0755,NULL,NULL));
    const struct vfs_boot_mount mounts[]={
        {.target="/child",.create=initial_volume,.context=child},
        {.target="/absent",.create=initial_devices}
    };
    assert(vfs_system_bootstrap(initial_volume,root,mounts,2)==-ENOENT);
    assert(!vfs_system_namespace() && !vfs_reclaim_pending());
    assert(!root->ready && !root->vfs_mounts && !storage_inode_volume_busy(3));
    assert(!child->ready && !child->vfs_mounts && !storage_inode_volume_busy(4));
    puts("PASS initial managed mount rollback: preserves ENOENT and retires child and root after dropping graph-owned pins");
}

static void initial_namespace(void)
{
    struct vfs_boot_mount mounts[]={
        {.target="/mnt",.create=initial_volume,.context=&g_volumes[2]},
        {.target="/devices",.create=initial_devices},
        {.target="/absent",.create=initial_devices}
    };
    assert(!vfs_system_namespace());
    assert(vfs_system_bootstrap(initial_volume,&g_volumes[0],mounts,3)==-ENOENT);
    assert(!vfs_system_namespace());
    assert(!storage_inode_volume_busy(0) && !storage_inode_volume_busy(2));
    bool succeeded=false;
    for(int64_t budget=0;budget<45;++budget) {
        test_fail_heap_after=budget;
        int rc=vfs_system_bootstrap(initial_volume,&g_volumes[0],mounts,2);
        test_fail_heap_after=-1;
        if(!rc) {
            struct vfs_namespace *ns=vfs_system_namespace();assert(ns);
            struct vfs_path root={0},path={0};assert(!vfs_namespace_root(ns,&root));
            static struct task initial;
            initial=(struct task){0};assert(!sched_task_fs_start(&initial,ns));
            assert(vfs_path_equal(&initial.fs_paths.root,&root) && vfs_path_equal(&initial.fs_paths.cwd,&root));
            assert(vfs_namespace_destroy(ns)==-EBUSY);
            assert(!vfs_path_lookup(ns,&root,&root,"/mnt/new",0,&path));
            assert(vfs_path_node(&path)->volume_id==2);vfs_path_put(&path);
            assert(!vfs_path_lookup(ns,&root,&root,"/devices/null",0,&path));
            assert(vfs_path_node(&path)->first_cluster==STORAGE_DEV_KIND_NULL);
            vfs_path_put(&path);vfs_path_put(&root);sched_task_fs_release(&initial);
            assert(!vfs_namespace_destroy(ns));succeeded=true;
        } else assert(rc==-ENOMEM);
        assert(!vfs_system_namespace());
        assert(!storage_inode_volume_busy(0) && !storage_inode_volume_busy(2));
    }
    assert(succeeded);
    struct vfs_boot_mount generated={.target="/initial-generated",.create=initial_devices,.create_directory=true};
    struct vfs_boot_mount missing_parent={.target="/initial-missing/child",.create=initial_devices,.create_directory=true};
    assert(vfs_system_bootstrap(initial_volume,&g_volumes[0],&missing_parent,1)==-ENOENT);
    assert(!tmpfs_create(g_volumes[0].tmpfs,"/initial-not-directory",LINUX_S_IFREG|0600,NULL,NULL));
    struct vfs_boot_mount not_directory={.target="/initial-not-directory",.create=initial_devices,.create_directory=true};
    assert(vfs_system_bootstrap(initial_volume,&g_volumes[0],&not_directory,1)==-ENOTDIR);
    assert(!tmpfs_unlink(g_volumes[0].tmpfs,"/initial-not-directory",false));
    bool generated_success=false;
    for(int64_t budget=0;budget<50;++budget) {
        test_fail_heap_after=budget;
        int rc=vfs_system_bootstrap(initial_volume,&g_volumes[0],&generated,1);
        test_fail_heap_after=-1;
        if(!rc){assert(!vfs_namespace_destroy(vfs_system_namespace()));generated_success=true;}
        else assert(rc==-ENOMEM && !vfs_system_namespace());
        assert(!storage_inode_volume_busy(0));
        struct storage_node target;
        rc=tmpfs_lookup(g_volumes[0].tmpfs,generated.target,&target);
        if(!rc) {
            struct linux_stat_abi status;assert(!tmpfs_stat(g_volumes[0].tmpfs,target.first_cluster,&status));
            assert((status.st_mode&07777)==0755 && !status.st_uid && !status.st_gid);
            assert(!tmpfs_unlink(g_volumes[0].tmpfs,generated.target,true));
        } else assert(rc==-ENOENT);
    }
    assert(generated_success);
    assert(!tmpfs_create(g_volumes[0].tmpfs,generated.target,LINUX_S_IFDIR|0701,NULL,NULL));
    struct storage_node target;assert(!tmpfs_lookup(g_volumes[0].tmpfs,generated.target,&target));
    struct reliefos_permissions mode={0701,123,456};
    assert(!tmpfs_permissions(g_volumes[0].tmpfs,target.first_cluster,&mode,true));
    assert(!vfs_system_bootstrap(initial_volume,&g_volumes[0],&generated,1));
    assert(!vfs_namespace_destroy(vfs_system_namespace()));
    struct linux_stat_abi preserved;assert(!tmpfs_stat(g_volumes[0].tmpfs,target.first_cluster,&preserved));
    assert((preserved.st_mode&07777)==0701 && preserved.st_uid==123 && preserved.st_gid==456);
    assert(!tmpfs_unlink(g_volumes[0].tmpfs,generated.target,true));
    puts("PASS initial shared namespace: publish only after every mount, failed attachment rollback, allocation-failure cleanup and actual devfs/storage crossings");
    puts("PASS optional initial mount directory:50 allocation budgets, missing parents/type errors and existing metadata preserved");
}

/* Only these two factory boundaries use independent RAM roots in this storage
 * bootstrap fixture. The procfs/inventory suites exercise the real providers;
 * this test composes the real root/devtmpfs/volume/shm builder and rollback. */
static bool initial_sysfs_error;
static char proc_fixture_options[128];
static struct storage_volume *boot_device_volume;
/** @brief Check boot rollback retires every temporary runtime instance.
 * @return None. The shared device backing retains exactly one private mount.
 */
static void initial_runtime_retired(void)
{
    assert(boot_device_volume && boot_device_volume->vfs_mounts==1);
    for(uint32_t id=STORAGE_RUNTIME_TMPFS_FIRST;id<=STORAGE_RUNTIME_TMPFS_LAST;++id)
        assert(storage_mounted_volume(id)==
            (id==boot_device_volume->volume_id ? boot_device_volume : NULL));
}
/** @brief Validate the proc options used by this constructor-boundary fixture. */
int proc_validate_mount_options(const char *options)
{
    return !strcmp(options,"hidepid=invisible") || !strcmp(options,"gid=77") ? 0 : -EINVAL;
}
static struct pid_namespace *proc_fixture_pid_ns;
/** @brief Capture the requested PID view and options at the constructor boundary.
 * @param namespace Borrowed captured PID namespace, NULL for the initial view.
 * @param options Borrowed mount options. @param out Receives the fixture mount.
 * @return Zero or the production storage constructor error. */
int proc_create_vfs_mount_in_namespace(struct pid_namespace *namespace,
                                      const char *options,struct vfs_mount **out)
{
    assert(!vfs_system_namespace());
    assert(strlen(options)<sizeof(proc_fixture_options));
    strcpy(proc_fixture_options,options);
    proc_fixture_pid_ns=namespace;
    return storage_create_vfs_mount(&g_volumes[4],NULL,out);
}
int proc_create_vfs_mount_options(const char *options,struct vfs_mount **out)
{return proc_create_vfs_mount_in_namespace(NULL,options,out);}
int proc_create_vfs_mount(struct vfs_mount **out)
{return proc_create_vfs_mount_options("",out);}
static struct net_namespace *sysfs_fixture_network;
int sysfs_create_vfs_mount_in_net(struct net_namespace *network,struct vfs_mount **out)
{
    assert(!vfs_system_namespace());
    sysfs_fixture_network=network;
    if(initial_sysfs_error){*out=NULL;return -EIO;}
    return storage_create_vfs_mount(&g_volumes[5],NULL,out);
}
int sysfs_create_vfs_mount(struct vfs_mount **out)
{
    const struct task *task=sched_current_task();
    return sysfs_create_vfs_mount_in_net(task ? task->net_ns : NULL,out);
}
/** @brief Verify default and explicit access policy on actual boot attachments.
 * @return None. Uses the production bootstrap/tmpfs graph, restores raw volume
 * flags and wall clock, and retires every new namespace and volatile shm.
 */
static void initial_root_access_policy(void)
{
    static const struct {
        uint64_t input, policy;
        unsigned forced_readonly;
    } cases[]={
        {0,MS_RELATIME,0},
        {MS_NOATIME,MS_NOATIME,0},
        {MS_STRICTATIME,0,0},
        {MS_STRICTATIME|MS_NOATIME|MS_RELATIME,0,0},
        {MS_NODIRATIME|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_SYNCHRONOUS|MS_DIRSYNC|MS_LAZYTIME,
         MS_NODIRATIME|MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_RELATIME,0},
        {0,MS_RDONLY|MS_RELATIME,1},
        {0,MS_RDONLY|MS_RELATIME,2}
    };
    uint64_t saved_flags=g_volumes[0].mount_flags,saved_clock=test_wall_seconds;
    uint32_t saved_readonly=g_volumes[0].read_only_reason;
    const struct storage_filesystem_ops *saved_ops=g_volumes[0].fs_ops;
    struct storage_filesystem_ops readonly_ops=*saved_ops;readonly_ops.flags|=STORAGE_FS_READONLY;
    for(size_t i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        g_volumes[0].mount_flags=cases[i].input;
        g_volumes[0].fs_ops=cases[i].forced_readonly==1 ? &readonly_ops : saved_ops;
        g_volumes[0].read_only_reason=cases[i].forced_readonly==2 ? STORAGE_EXT4_READ_ONLY_JOURNAL_CORRUPT : saved_readonly;
        assert(!storage_namespace_bootstrap());
        struct vfs_namespace *ns=vfs_system_namespace();assert(ns);
        struct vfs_path root={0},file={0};assert(!vfs_namespace_root(ns,&root));
        assert((vfs_path_mount_flags(&root)&VFS_MOUNT_POLICY_MASK)==cases[i].policy);
        assert(g_volumes[0].mount_flags==cases[i].input);
        struct linux_statfs_abi filesystem;assert(!vfs_path_statfs(&root,&filesystem));
        assert(!!(filesystem.f_flags&LINUX_ST_RELATIME)==!!(cases[i].policy&MS_RELATIME));
        if(!cases[i].forced_readonly)assert(!vfs_kernel_write_file(ns,"/initial-atime","x",1));
        assert(!vfs_path_lookup(ns,&root,&root,"/initial-atime",0,&file));
        if(cases[i].forced_readonly) {
            char table[4096];uint32_t length=0,written=99;
            assert(!vfs_read_mount_table(ns,&root,true,0,table,sizeof(table)-1,&length));table[length]=0;
            assert(strstr(table," / / ro,relatime - "));
            assert(vfs_path_write(&file,0,"x",1,&written)==-EROFS && !written);
        } else {
            test_wall_seconds=saved_clock+i*10;
            int64_t initial=(int64_t)test_wall_seconds+1;
            /* A future atime is strictly newer than both mtime and ctime, so a
             * relatime read must retain it while strict reads advance each second. */
            assert(!vfs_path_utimens(&file,&(struct linux_timespec){initial,0},&(struct linux_timespec){1,0}));
            for(unsigned second=2;second<5;++second) {
                test_wall_seconds=saved_clock+i*10+second;
                char byte=0;uint32_t got=0;struct linux_stat_abi status;
                assert(!vfs_path_read(&file,0,&byte,1,&got) && got==1 && byte=='x');
                assert(!vfs_path_stat(&file,&status));
                assert(status.atime_sec==((cases[i].policy&(MS_RELATIME|MS_NOATIME)) ? initial : (int64_t)test_wall_seconds));
            }
            if(cases[i].policy&MS_RELATIME) {
                test_wall_seconds=(uint64_t)initial+86400;
                char byte;uint32_t got;struct linux_stat_abi status;
                assert(!vfs_path_read(&file,0,&byte,1,&got) && got==1);
                assert(!vfs_path_stat(&file,&status) && status.atime_sec==(int64_t)test_wall_seconds);
            }
        }
        vfs_path_put(&file);vfs_path_put(&root);assert(!vfs_namespace_destroy(ns));
        initial_runtime_retired();
    }
    g_volumes[0].mount_flags=saved_flags;g_volumes[0].fs_ops=saved_ops;
    g_volumes[0].read_only_reason=saved_readonly;test_wall_seconds=saved_clock;
    assert(!tmpfs_unlink(g_volumes[0].tmpfs,"/initial-atime",false));
    puts("PASS boot root default relatime, explicit noatime/strictatime, statfs, cross-second reads and unchanged volume flags");
}

/** @brief Verify writable boot devices and rollback with every disk slot occupied.
 * @param rootfs Borrowed base tmpfs for the boot mountpoints.
 */
static void production_initial_namespace(struct tmpfs_super *rootfs)
{
    assert(!tmpfs_create(rootfs,"/boot",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(rootfs,"/mount-label-destination",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(rootfs,"/dev",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(rootfs,"/proc",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(rootfs,"/sys",LINUX_S_IFDIR|0755,NULL,NULL));
    for(unsigned slot=4;slot<=5;++slot) {
        struct tmpfs_super *fs=NULL;assert(!tmpfs_new(slot,0,"size=0,nr_inodes=0",0,0,&fs));
        g_volumes[slot]=(struct storage_volume){.volume_id=slot,.kind=STORAGE_VOLUME_ANONYMOUS,.ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,.tmpfs=fs};
    }
    /* Occupied non-optical disk slots are not themselves boot attachments. */
    for(unsigned slot=STORAGE_VOLUME_DYNAMIC_FIRST;slot<STORAGE_MAX_VOLUMES;++slot)
        if(!g_volumes[slot].ready)
            g_volumes[slot]=(struct storage_volume){.volume_id=slot,.ready=true};

    initial_sysfs_error=true;
    assert(storage_namespace_bootstrap()==-EIO && !vfs_system_namespace());
    boot_device_volume=storage_mounted_volume(STORAGE_RUNTIME_TMPFS_FIRST);
    initial_runtime_retired();initial_sysfs_error=false;
    bool success=false;
    for(int budget=0;budget<80;++budget) {
        test_fail_heap_after=budget;int rc=storage_namespace_bootstrap();test_fail_heap_after=-1;
        if(rc)assert(rc==-ENOMEM && !vfs_system_namespace());
        else {
            struct vfs_namespace *ns=vfs_system_namespace();assert(ns);
            struct vfs_path root={0},node={0};assert(!vfs_namespace_root(ns,&root));
            assert(!vfs_path_lookup(ns,&root,&root,"/boot",0,&node));
            assert(node.mount == root.mount);
            vfs_path_put(&node);
            /* A normal alias is attached through the actual VFS API, never a
             * filename field inside its shared filesystem instance. */
            struct vfs_path alias_point={0};struct vfs_mount *alias_mount=NULL;
            assert(!vfs_path_lookup(ns,&root,&root,"/mnt",0,&alias_point));
            assert(!storage_create_vfs_mount(&g_volumes[2],NULL,&alias_mount));
            assert(!vfs_mount_attach(ns,alias_mount,&alias_point));vfs_mount_put(alias_mount);vfs_path_put(&alias_point);
            struct vfs_path devices={0},journal_link={0};
            struct reliefos_permissions link_mode={0777,0,0};
            const char *journal_target="/run/systemd/journal/dev-log";
            assert(!vfs_path_lookup(ns,&root,&root,"/dev",0,&devices));
            assert(!strcmp(devices.mount->filesystem,"devtmpfs"));
            assert(vfs_path_context(&devices)==boot_device_volume);
            assert(!(vfs_path_mount_flags(&devices)&MS_RDONLY));
            assert(!vfs_path_create_node(&devices,"log",LINUX_S_IFLNK,&link_mode,
                journal_target,&journal_link));
            char target[64]={0};size_t target_length=0;
            assert(!vfs_path_readlink(&journal_link,target,sizeof(target),&target_length));
            assert(target_length==strlen(journal_target) && !memcmp(target,journal_target,target_length));
            struct vfs_mount *device_alias=NULL;struct vfs_path alias_root={0},alias_link={0};
            assert(!devtmpfs_create_vfs_mount(NULL,0,NULL,&device_alias));
            assert(!vfs_mount_detached_root(device_alias,&alias_root));vfs_mount_put(device_alias);
            assert(!vfs_path_lookup_child(&alias_root,"log",&alias_link));
            assert(vfs_path_same_inode(&journal_link,&alias_link));
            vfs_path_put(&alias_link);vfs_path_put(&alias_root);
            assert(!vfs_path_remove(ns,&journal_link,false));
            vfs_path_put(&journal_link);vfs_path_put(&devices);
            assert(!vfs_path_lookup(ns,&root,&root,"/dev/null",0,&node));
            struct linux_stat_abi device_status;
            assert(!vfs_path_stat(&node,&device_status));
            assert((device_status.st_mode&LINUX_S_IFMT)==LINUX_S_IFCHR && device_status.st_rdev==0x103);
            vfs_path_put(&node);
            assert(!vfs_path_lookup(ns,&root,&root,"/proc",0,&node));assert(vfs_path_node(&node)->volume_id==4);vfs_path_put(&node);
            assert(!vfs_path_lookup(ns,&root,&root,"/sys",0,&node));assert(vfs_path_node(&node)->volume_id==5);vfs_path_put(&node);
            assert(!vfs_path_lookup(ns,&root,&root,"/mnt/new",0,&node));assert(vfs_path_node(&node)->volume_id==2);vfs_path_put(&node);
            assert(!vfs_path_lookup(ns,&root,&root,"/dev/shm",0,&node));
            assert(vfs_path_node(&node)->flags&STORAGE_NODE_FLAG_TMPFS);
            uint32_t shm_id=vfs_path_node(&node)->volume_id;
            assert(shm_id>=STORAGE_RUNTIME_TMPFS_FIRST &&
                vfs_path_context(&node)==storage_mounted_volume(shm_id));
            struct reliefos_permissions mode;assert(!vfs_path_permissions(&node,&mode,false));
            assert(mode.mode==01777 && !mode.uid && !mode.gid);
            create_held_file(&node,true);vfs_path_put(&node);
            struct vfs_path mounted={0},destination={0};char diagnostic[64];
            assert(!vfs_path_lookup(ns,&root,&root,"/mnt",0,&mounted));
            assert(!vfs_path_lookup(ns,&root,&root,"/mount-label-destination",0,&destination));
            assert(!g_volumes[2].data_partition_mount && !g_volumes[2].source_disk_id && !g_volumes[2].source_partition_index);
            assert(!vfs_namespace_context_mountpoint(ns,&g_volumes[2],diagnostic,sizeof(diagnostic)) && !strcmp(diagnostic,"/mnt"));
            assert(!vfs_mount_move(ns,&mounted,&destination));
            assert(!vfs_namespace_context_mountpoint(ns,&g_volumes[2],diagnostic,sizeof(diagnostic)) && !strcmp(diagnostic,"/mount-label-destination"));
            assert(vfs_namespace_context_mountpoint(ns,&g_volumes[2],diagnostic,3)==-ENAMETOOLONG && !diagnostic[0]);
            vfs_path_put(&mounted);vfs_path_put(&destination);vfs_path_put(&root);
            assert(!vfs_namespace_destroy(ns));
            assert(!storage_mounted_volume(shm_id));success=true;
        }
        initial_runtime_retired();
        for(unsigned slot=STORAGE_VOLUME_DYNAMIC_FIRST;slot<STORAGE_MAX_VOLUMES;++slot)
            assert(g_volumes[slot].ready);
        for(unsigned slot=0;slot<STORAGE_MAX_VOLUMES;++slot)assert(!storage_inode_volume_busy(slot));
    }
    assert(success);
    initial_root_access_policy();
    for(unsigned slot=STORAGE_VOLUME_DYNAMIC_FIRST;slot<STORAGE_MAX_VOLUMES;++slot) {
        tmpfs_destroy(g_volumes[slot].tmpfs);g_volumes[slot]=(struct storage_volume){0};
    }
    puts("PASS storage initial namespace adapter: shared writable devtmpfs, journal symlink, device identity, sticky shm,80 allocation budgets and failed-provider rollback");
}

#include "mount_fixture_ops.h"

/** @brief Exercise native cluster atime, aliases and orphan-record reuse.
 * @param ns Actual namespace. @param root Retained original root.
 * @param extended True for exFAT, false for FAT32.
 * @return Persisted quantized atime of /time-persist; restores the test clock.
 * All mutation and lifetime operations use actual VFS/native codecs.
 */
static int64_t cluster_access_policy(struct vfs_namespace *ns,const struct vfs_path *root,bool extended)
{
    struct storage_volume *volume=vfs_path_context(root);
    struct vfs_path file={0},point={0},alias={0},other={0};struct vfs_mount *mount=NULL;
    assert(!vfs_kernel_write_file(ns,"/time-file","time",4));
    assert(!vfs_path_lookup(ns,root,root,"/time-file",0,&file));
    assert(!vfs_kernel_mkdir(ns,"/time-alias",0755));
    assert(!vfs_path_lookup(ns,root,root,"/time-alias",0,&point));
    assert(!storage_create_vfs_mount(volume,NULL,&mount) && !vfs_mount_attach(ns,mount,&point));vfs_mount_put(mount);
    assert(!vfs_path_lookup(ns,root,root,"/time-alias",0,&alias));
    assert(!vfs_path_lookup(ns,root,root,"/time-alias/time-file",0,&other));
    uint64_t saved=test_wall_seconds,saved_flags=vfs_path_mount_flags(root);
    assert(!vfs_path_remount(root,MS_STRICTATIME) && !vfs_path_remount(&alias,MS_NOATIME));
    char byte;uint32_t got;struct linux_stat_abi one,two;
    assert(!vfs_path_read(&file,0,&byte,1,&got) && got==1);
    int64_t first=extended ? (int64_t)(test_wall_seconds&~UINT64_C(1)) : (int64_t)(test_wall_seconds/86400*86400);
    assert(!vfs_path_stat(&other,&one) && one.atime_sec==first && !one.atime_nsec);
    test_wall_seconds+=172805;
    assert(!vfs_path_read(&other,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(&file,&one) && one.atime_sec==first);
    assert(!vfs_path_remount(&alias,MS_STRICTATIME));
    assert(!vfs_path_read(&other,0,&byte,1,&got) && got==1);
    int64_t later=extended ? (int64_t)(test_wall_seconds&~UINT64_C(1)) : (int64_t)(test_wall_seconds/86400*86400);
    assert(!vfs_path_stat(&file,&one) && one.atime_sec==later);
    assert(!vfs_path_remount(&alias,MS_RDONLY|MS_STRICTATIME));
    test_wall_seconds+=86400;
    assert(!vfs_path_read(&file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(&file,&one) && one.atime_sec==later);
    assert(!vfs_path_remount(&alias,MS_STRICTATIME));
    vfs_path_put(&other);assert(!vfs_mount_unmount(ns,&alias));vfs_path_put(&alias);
    assert(!vfs_path_remove(ns,&point,true));vfs_path_put(&point);
    assert(!mount_fixture_rename(ns,"/time-file","/time-moved"));
    assert(!vfs_path_stat(&file,&one) && one.atime_sec==later);
    assert(!mount_fixture_remove(ns,"/time-moved",false));
    assert(!vfs_kernel_write_file(ns,"/time-moved","new",3));
    assert(!vfs_path_lookup(ns,root,root,"/time-moved",0,&other));
    assert(!vfs_path_stat(&other,&one));
    assert(!vfs_path_read(&file,0,&byte,1,&got) && got==1 && byte=='t');
    assert(!vfs_path_stat(&other,&two) && two.atime_sec==one.atime_sec && two.atime_nsec==one.atime_nsec);
    int64_t orphan=extended ? (int64_t)(test_wall_seconds&~UINT64_C(1)) : (int64_t)(test_wall_seconds/86400*86400);
    assert(!vfs_path_stat(&file,&two) && two.atime_sec==orphan && !two.st_nlink);
    vfs_path_put(&other);vfs_path_put(&file);
    assert(!mount_fixture_remove(ns,"/time-moved",false));
    assert(!vfs_kernel_write_file(ns,"/time-persist","persist",7));
    assert(!vfs_path_lookup(ns,root,root,"/time-persist",0,&file));
    assert(!vfs_path_read(&file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(&file,&one) && one.atime_sec==orphan);
    if(extended) {
        struct exfat_dir_ref ref;struct exfat_entry_timestamps raw;
        assert(!exfat_node_ref(vfs_path_node(&file),&ref) && !exfat_entry_times_read(&ref,&raw));
        struct storage_dos_time encoded;assert(!storage_dos_encode(orphan+3600,0,&encoded));
        exfat_put_u16(raw.bytes+8,encoded.clock);exfat_put_u16(raw.bytes+10,encoded.date);raw.bytes[16]=0x84;
        assert(!exfat_entry_times_write(&ref,&raw));
        int64_t check;uint32_t fraction;
        exfat_timestamp_decode(0x21,0,155,0x84,&check,&fraction);
        assert(check==315529201 && fraction==550000000);
        exfat_timestamp_decode(0x21,0,155,0xfc,&check,&fraction);
        assert(check==315536401 && fraction==550000000);
    }
    assert(!mount_fixture_rename(ns,"/time-persist","/time-stage"));
    assert(!vfs_path_stat(&file,&one) && one.atime_sec==orphan);
    assert(!vfs_kernel_write_file(ns,"/time-saved","destination",11));
    assert(!mount_fixture_rename(ns,"/time-stage","/time-saved"));
    assert(!vfs_path_stat(&file,&one) && one.atime_sec==orphan);vfs_path_put(&file);
    uint64_t restore=saved_flags;if(!(restore&(MS_NOATIME|MS_RELATIME)))restore|=MS_STRICTATIME;
    assert(!vfs_path_remount(root,restore));test_wall_seconds=saved;
    puts("PASS native FAT/exFAT atime policy, coarse resolution, readonly aliases and unlinked slot reuse isolation");
    return orphan;
}
/** @brief Reopen native cluster metadata after all inode caches have been purged.
 * @param volume Borrowed ready instance. @param expected Persisted access time.
 * @return None; balances the complete new namespace and purges its idle inode cache.
 */
static void cluster_access_persisted(struct storage_volume *volume,int64_t expected)
{
    struct vfs_namespace ns={0};struct vfs_path root={0},file={0};
    assert(!mount_fixture_begin(&ns,volume,&root));
    assert(!vfs_path_lookup(&ns,&root,&root,"/time-saved",0,&file));
    struct linux_stat_abi status;assert(!vfs_path_stat(&file,&status) && status.atime_sec==expected && !status.atime_nsec);
    vfs_path_put(&file);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && !storage_inode_purge_volume(volume->volume_id));
}

struct readonly_fat_image {
    const uint8_t *bytes;
    uint32_t sectors,reads;
    bool partitioned;
    uint8_t mbr[512];
};
static int readonly_fat_read(void *context,uint64_t first,uint32_t count,void *buffer)
{
    struct readonly_fat_image *image=context;uint8_t *out=buffer;
    uint64_t blocks=image->sectors+(image->partitioned ? 1u : 0u);
    if(first>blocks || count>blocks-first)return -EIO;
    ++image->reads;
    for(uint32_t i=0;i<count;++i) {
        uint64_t sector=first+i;
        const uint8_t *source=image->partitioned && !sector ? image->mbr :
            image->bytes+(sector-(image->partitioned ? 1u : 0u))*512u;
        memcpy(out+i*512u,source,512);
    }
    return 0;
}
static uint32_t readonly_disk_slot(uint64_t device)
{
    assert(!storage_refresh_disks());
    for(uint32_t i=0;i<g_install_disk_count;++i)if(g_install_disks[i].device==device)return i;
    abort();
}
/* Use a real generated FAT filesystem and registered readonly transports to
 * exercise both native creation paths, rather than only geometry admission. */
static void readonly_fat_mounts(const uint8_t *bytes,uint32_t sectors)
{
    static const struct block_device_operations operations={.read=readonly_fat_read};
    struct readonly_fat_image image={.bytes=bytes,.sectors=sectors,.partitioned=true};
    image.mbr[510]=0x55;image.mbr[511]=0xaa;
    uint8_t *entry=image.mbr+446;entry[4]=0x0c;entry[8]=1;
    for(unsigned i=0;i<4;++i)entry[12+i]=(uint8_t)(sectors>>(i*8));
    struct block_device_registration device={.info={.device=block_device_allocate_number(false),
        .blocks=(uint64_t)sectors+1,.block_size=512,.max_blocks=128,.flags=BLOCK_DEVICE_READ_ONLY,
        .transport=BLOCK_TRANSPORT_USB},.operations=&operations,.context=&image};
    assert(!register_block_device(&device));uint32_t disk=readonly_disk_slot(device.info.device);
    uint32_t slot=UINT32_MAX;bool created=true;
    assert(storage_open_block_partition(disk,0,"vfat",0,&slot,&created)==-EROFS && !image.reads);
    assert(!storage_open_block_partition(disk,0,"vfat",MS_RDONLY,&slot,&created) && created && image.reads);
    struct storage_volume *volume=&g_volumes[slot];
    assert(volume->ready && volume->filesystem==STORAGE_FILESYSTEM_FAT32 && (volume->mount_flags&MS_RDONLY));
    uint8_t sector[512]={0};assert(block_device_write(&volume->device_ref,0,1,sector)==-EROFS);
    storage_destroy_volume(volume);*volume=(struct storage_volume){0};
    assert(!unregister_block_device(&device));

    image.partitioned=false;image.reads=0;
    device.info.device=block_device_allocate_number(false);device.info.blocks=sectors;
    assert(!register_block_device(&device));disk=readonly_disk_slot(device.info.device);
    struct storage_volume whole={.volume_id=STORAGE_MAX_VOLUMES-1};
    assert(storage_mount_whole_filesystem(&whole,disk,"vfat")==-EROFS && !image.reads);
    whole.mount_flags=MS_RDONLY;
    assert(!storage_mount_whole_filesystem(&whole,disk,"vfat") && image.reads);
    assert(whole.ready && whole.filesystem==STORAGE_FILESYSTEM_FAT32 && (whole.mount_flags&MS_RDONLY));
    storage_destroy_volume(&whole);assert(!unregister_block_device(&device));
    puts("PASS native read-only FAT partition and whole-device mounts; writable admission and raw writes rejected");
}

static void cluster_filesystem(const char *input,const char *output,bool extended)
{
    FILE *file=fopen(input,"rb");assert(file && !fseek(file,0,SEEK_END));
    long bytes=ftell(file);assert(bytes>0 && !fseek(file,0,SEEK_SET));
    struct storage_volume *volume=&g_volumes[0];
    *volume=(struct storage_volume){.volume_id=0,
        .esp_start_lba=1,.exfat_start_lba=1,
        .esp_sector_count=(uint64_t)bytes/512,.exfat_sector_count=(uint64_t)bytes/512};
    uint8_t *image=calloc(1,(size_t)bytes+512);assert(image);
    test_memory_bind(volume,image,(uint64_t)bytes+512);
    assert(fread(test_memory_bytes(volume)+512,1,(size_t)bytes,file)==(size_t)bytes && !fclose(file));
    runtime_block_mount_api(image+512, (uint32_t)((uint64_t)bytes/512), extended ? "exfat" : "vfat");
    if(!extended)readonly_fat_mounts(image+512,(uint32_t)((uint64_t)bytes/512));
    g_active_volume=volume;assert(!(extended ? exfat_mount() : fat32_mount()));
    volume->fs_ops=extended ? &storage_exfat_ops : &storage_fat_ops;
    struct storage_filesystem_ops traced_filesystem=*volume->fs_ops;
    struct storage_cluster_ops traced_clusters;
    cluster_provider_trace(&traced_clusters,traced_filesystem.cluster);
    traced_filesystem.cluster=&traced_clusters;volume->fs_ops=&traced_filesystem;
    volume->ready=true;storage_cache_invalidate();
    struct vfs_mount *mount=NULL;struct vfs_namespace ns={0};
    assert(!storage_create_vfs_mount(volume,NULL,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    struct vfs_path root={0},held={0};assert(!vfs_namespace_root(&ns,&root));
    volume->fat_options=(struct fat_mount_options){.uid=1701,.gid=2701,.fmask=0022,.dmask=0022};
    int64_t persisted_access=cluster_access_policy(&ns,&root,extended);
    assert(!vfs_kernel_write_file(&ns,"/demo.ko","retained",8));
    struct storage_node value,empty1,empty2;struct storage_inode_ref *pin=NULL,*one=NULL,*two=NULL;
    assert(!mount_fixture_lookup(&ns,"/demo.ko",&value));
    assert(!storage_inode_get(&value,&pin) && pin);
    assert(!vfs_kernel_write_file(&ns,"/empty1","",0) && !vfs_kernel_write_file(&ns,"/empty2","",0));
    assert(!mount_fixture_lookup(&ns,"/empty1",&empty1) && !mount_fixture_lookup(&ns,"/empty2",&empty2));
    assert(!empty1.first_cluster && !empty2.first_cluster);
    assert(!storage_inode_get(&empty1,&one) && one);
    assert(!storage_inode_get(&empty2,&two) && two && two!=one);
    assert(!storage_inode_deny_write(one));
    assert(storage_inode_write_get(one)==-ETXTBSY && !storage_inode_write_get(two));
    storage_inode_write_put(two);storage_inode_allow_write(one);
    assert(!storage_inode_put(one) && !storage_inode_put(two));
    assert(!storage_inode_deny_write(pin));uint32_t got=0;
    assert(mount_fixture_write(&ns,"/demo.ko",0,"X",1,&got)==-ETXTBSY);
    assert(mount_fixture_truncate(&ns,"/demo.ko",0)==-ETXTBSY);
    storage_inode_allow_write(pin);
    assert(!mount_fixture_rename(&ns,"/demo.ko","/moved.ko"));
    assert(!storage_write_held_node(&value,8,"!",1,&got) && got==1);
    char content[32]={0};assert(!storage_read_node(&value,0,content,sizeof(content),&got));
    assert(got==9 && !memcmp(content,"retained!",9));
    assert(!mount_fixture_remove(&ns,"/moved.ko",false));
    assert(!vfs_kernel_write_file(&ns,"/replacement","new",3));
    assert(!storage_truncate_held_node(&value,0));
    assert(!storage_write_held_node(&value,9,"X",1,&got) && got==1);
    memset(content,0xa5,sizeof(content));assert(!storage_read_node(&value,0,content,sizeof(content),&got));
    assert(got==10 && content[9]=='X');for(unsigned i=0;i<9;++i)assert(!content[i]);
    assert(mount_fixture_other_inode_users(&root) && !storage_inode_put(pin));
    assert(!mount_fixture_other_inode_users(&root));
    struct storage_node replacement;assert(!mount_fixture_lookup(&ns,"/replacement",&replacement));
    assert(!storage_read_node(&replacement,0,content,sizeof(content),&got) && got==3 && !memcmp(content,"new",3));
    size_t cluster_bytes=volume->cluster_bytes,capacity=6*cluster_bytes+64;
    uint8_t *expected=calloc(1,capacity),*actual=malloc(capacity);assert(expected && actual);
    for(size_t i=0;i<cluster_bytes-3;++i)expected[i]=(uint8_t)(i*19+7);
    assert(!vfs_kernel_write_file(&ns,"/large",expected,(uint32_t)cluster_bytes-3));
    struct storage_node large,victim;struct storage_inode_ref *large_pin=NULL,*victim_pin=NULL;
    assert(!mount_fixture_lookup(&ns,"/large",&large) && !storage_inode_get(&large,&large_pin) && large_pin);
    /* Occupy the next extent to force exFAT's old NoFatChain file to grow
     * through noncontiguous clusters, rather than accidentally testing only
     * a one-cluster/contiguous fast path. */
    assert(!vfs_kernel_write_file(&ns,"/fragment",expected,(uint32_t)(2*cluster_bytes+7)));
    size_t end=3*cluster_bytes+12;
    memcpy(expected+end-4,"tail",4);
    assert(!storage_write_held_node(&large,end-4,"tail",4,&got) && got==4);
    assert(!storage_read_node(&large,0,actual,(uint32_t)capacity,&got) && got==end && !memcmp(actual,expected,end));
    assert(!storage_truncate_held_node(&large,cluster_bytes+7));
    memset(expected+cluster_bytes+7,0,capacity-cluster_bytes-7);end=5*cluster_bytes+37;
    assert(!storage_truncate_held_node(&large,end));
    memcpy(expected+cluster_bytes-2,"crossing",8);
    assert(!storage_write_held_node(&large,cluster_bytes-2,"crossing",8,&got) && got==8);
    assert(!storage_read_node(&large,0,actual,(uint32_t)capacity,&got) && got==end && !memcmp(actual,expected,end));
    assert(!vfs_kernel_write_file(&ns,"/victim","victim",6));
    assert(!mount_fixture_lookup(&ns,"/victim",&victim) && !storage_inode_get(&victim,&victim_pin) && victim_pin);
    assert(!mount_fixture_rename(&ns,"/large","/victim"));
    assert(!storage_read_node(&victim,0,content,sizeof(content),&got) && got==6 && !memcmp(content,"victim",6));
    assert(!storage_read_node(&large,0,actual,(uint32_t)capacity,&got) && got==end && !memcmp(actual,expected,end));
    assert(!storage_inode_put(victim_pin) && !storage_inode_put(large_pin));
    assert(!mount_fixture_remove(&ns,"/victim",false) && !mount_fixture_remove(&ns,"/fragment",false));
    free(expected);free(actual);
    assert(!vfs_kernel_mkdir(&ns,"/helddir",0755));struct storage_node directory;struct storage_inode_ref *directory_pin=NULL;
    assert(!mount_fixture_lookup(&ns,"/helddir",&directory) && !storage_inode_get(&directory,&directory_pin) && directory_pin);
    assert(!mount_fixture_remove(&ns,"/helddir",true) && mount_fixture_other_inode_users(&root));
    uint64_t cursor=0;struct reliefos_dir_entry entry;
    assert(storage_readdir_node(&directory,&cursor,&entry)>=0);
    assert(!storage_inode_put(directory_pin) && !mount_fixture_other_inode_users(&root));
    /* Compare sequential appends with the same operations after a public
     * cache flush. Count real sector requests at the transport boundary,
     * rather than timing host RAM or assuming a particular cache layout. */
    size_t prefix=2048*cluster_bytes;uint8_t *zeros=calloc(1,prefix);assert(zeros);
    assert(!vfs_kernel_write_file(&ns,"/append",zeros,(uint32_t)prefix));
    assert(!vfs_kernel_write_file(&ns,"/gap",zeros,(uint32_t)cluster_bytes));free(zeros);
    struct storage_node append;struct storage_inode_ref *append_pin=NULL;
    assert(!mount_fixture_lookup(&ns,"/append",&append) && !storage_inode_get(&append,&append_pin) && append_pin);
    assert(!storage_write_held_node(&append,prefix,"s",1,&got) && got==1);
    uint64_t start_reads=filesystem_sector_reads;
    for(unsigned i=0;i<8;++i)assert(!storage_write_held_node(&append,prefix+1+i,"w",1,&got) && got==1);
    uint64_t warm_reads=filesystem_sector_reads-start_reads;
    start_reads=filesystem_sector_reads;
    for(unsigned i=0;i<8;++i) {
        storage_cache_invalidate();
        assert(!storage_write_held_node(&append,prefix+9+i,"c",1,&got) && got==1);
    }
    uint64_t cold_reads=filesystem_sector_reads-start_reads;
    printf("cluster append sector requests warm=%llu cold=%llu\n",
        (unsigned long long)warm_reads,(unsigned long long)cold_reads);fflush(stdout);
    assert(warm_reads<cold_reads);
    assert(!storage_read_node(&append,prefix,content,sizeof(content),&got) && got==17 &&
        !memcmp(content,"swwwwwwwwcccccccc",17));
    assert(!storage_inode_put(append_pin) && !mount_fixture_remove(&ns,"/append",false) && !mount_fixture_remove(&ns,"/gap",false));
    assert(!vfs_path_lookup(&ns,&root,&root,"replacement",0,&held));
    real_mount_description(&ns,&root,extended ? "exfat" : "vfat","rw");
    create_held_file(&root,true);
    struct vfs_path failed_create={0};struct reliefos_permissions failed_mode={0600,1900,2900};
    test_fail_heap_after=0;
    int failed_result=vfs_path_new_file(&root,"unpublished",&failed_mode,&failed_create);
    test_fail_heap_after=-1;
    assert(failed_result==-ENOMEM && !failed_create.mount);
    assert(vfs_path_lookup(&ns,&root,&root,"unpublished",0,&failed_create)==-ENOENT);
    assert(!vfs_path_read(&held,0,content,sizeof(content),&got));
    assert(got==3 && !memcmp(content,"new",3));vfs_path_put(&held);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && !storage_inode_volume_busy(0));
    ns=(struct vfs_namespace){0};assert(!storage_create_vfs_mount(volume,NULL,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));
    assert(!vfs_kernel_mkdir(&ns,"/secure",0755));
    assert(!vfs_kernel_write_file(&ns,"/secure/key","permissions",11));
    assert(!vfs_path_lookup(&ns,&root,&root,"secure/key",0,&held));
    struct reliefos_permissions permission={0604,1701,2701},seen;
    assert(!vfs_path_permissions(&held,&seen,false) && seen.mode==0755 && seen.uid==1701 && seen.gid==2701);
    assert(vfs_path_permissions(&held,&permission,true)==-EPERM);
    assert(!mount_fixture_rename(&ns,"/secure","/moved"));

    permission=(struct reliefos_permissions){0610,1702,2702};
    assert(vfs_path_permissions(&held,&permission,true)==-EPERM);
    assert(!vfs_path_permissions(&held,&seen,false) && seen.mode==0755 && seen.uid==1701 && seen.gid==2701);
    struct vfs_path fresh_metadata={0};
    assert(!vfs_path_lookup(&ns,&root,&root,"/moved/key",0,&fresh_metadata));
    assert(!vfs_path_permissions(&fresh_metadata,&seen,false));vfs_path_put(&fresh_metadata);
    assert(seen.mode==0755 && seen.uid==1701 && seen.gid==2701);

    assert(!mount_fixture_remove(&ns,"/moved/key",false));
    assert(!vfs_path_permissions(&held,&seen,false) && seen.mode==0755 && seen.uid==1701 && seen.gid==2701);
    vfs_path_put(&held);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && !storage_inode_volume_busy(0));
    puts("PASS FAT-family mount permissions survive rename and unlink");
    assert(!storage_inode_purge_volume(0));
    assert(!storage_sync_volume(0));
    cluster_access_persisted(volume,persisted_access);
    cluster_provider_checked();
    FILE *result=fopen(output,"wb");assert(result);
    assert(fwrite(test_memory_bytes(volume)+512,1,(size_t)bytes,result)==(size_t)bytes && !fclose(result));
    test_memory_release(volume);*volume=(struct storage_volume){0};storage_cache_invalidate();
    puts("PASS cluster filesystem held inode: empty-file identity, writer exclusion, rename, removed-file growth/truncate and slot reuse isolation");
}

/** @brief Verify actual disk atime through independent aliases and real native metadata.
 * @param ns Borrowed actual namespace. @param root Borrowed original root.
 * @param file Borrowed original regular inode. @param volume Shared native instance.
 * @return None; restores wall-clock fixture and original attachment policy.
 * All paths/providers and native transaction code remain production code.
 */
static void disk_access_policy(struct vfs_namespace *ns,const struct vfs_path *root,
                                   const struct vfs_path *file,struct storage_volume *volume)
{
    struct vfs_path point={0},alias={0},alias_file={0};struct vfs_mount *mount=NULL;
    assert(!vfs_kernel_mkdir(ns,"/atime-alias",0755));
    assert(!vfs_path_lookup(ns,root,root,"/atime-alias",0,&point));
    assert(!storage_create_vfs_mount(volume,NULL,&mount));
    assert(!vfs_mount_attach(ns,mount,&point));vfs_mount_put(mount);
    assert(!vfs_path_lookup(ns,root,root,"/atime-alias",0,&alias));
    assert(!vfs_path_lookup(ns,root,root,"/atime-alias/kept/file",0,&alias_file));
    uint64_t saved_clock=test_wall_seconds,saved_policy=vfs_path_mount_flags(root),shared=volume->mount_flags;
    assert(!vfs_path_remount(root,MS_RELATIME));
    assert(!vfs_path_remount(&alias,MS_NOATIME|MS_NODIRATIME));
    assert(!vfs_path_utimens(file,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}));
    char byte;uint32_t got;struct linux_stat_abi status;
    assert(!vfs_path_read(&alias_file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==111);
    assert(!vfs_path_read(file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(&alias_file,&status) && status.atime_sec==(int64_t)test_wall_seconds);
    int64_t future=(int64_t)test_wall_seconds+3600;
    assert(!vfs_path_utimens(file,&(struct linux_timespec){future,0},&(struct linux_timespec){1,0}));
    assert(!vfs_path_read(file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==future);
    /* Equality with ctime is itself a relatime trigger. Advance the controlled
     * clock before strict access so the subsequent relatime check is newer. */
    test_wall_seconds+=2;
    assert(!vfs_path_remount(&alias,MS_STRICTATIME));
    assert(!vfs_path_read(&alias_file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==(int64_t)test_wall_seconds);
    test_wall_seconds+=2;
    assert(!vfs_path_read(file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==(int64_t)test_wall_seconds-2);
    assert(!vfs_path_remount(root,MS_STRICTATIME));
    assert(!vfs_path_read(file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==(int64_t)test_wall_seconds);
    assert(!vfs_path_remount(root,MS_RELATIME));
    assert(!vfs_path_utimens(file,&(struct linux_timespec){(int64_t)test_wall_seconds-86400,0},&(struct linux_timespec){1,0}));
    assert(!vfs_path_read(file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==(int64_t)test_wall_seconds);
    assert(!vfs_path_utimens(file,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}));
    access_stat_failure=true;unsigned failures=access_stat_failures;
    assert(!vfs_path_read(file,0,&byte,1,&got) && got==1);access_stat_failure=false;
    assert(access_stat_failures==failures+1 && !volume->read_only_reason);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==111);
    assert(!vfs_path_read(file,0,NULL,0,&got) && !got);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==111);
    assert(!vfs_path_read(file,INT64_MAX,&byte,1,&got) && !got);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==(int64_t)test_wall_seconds);
    assert(!vfs_path_utimens(root,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}));
    assert(!vfs_path_remount(&alias,MS_RELATIME|MS_NODIRATIME));
    struct reliefos_dir_entry entry;uint64_t cursor=0;
    assert(vfs_path_readdir(&alias,&cursor,&entry)==1);
    assert(!vfs_path_stat(root,&status) && status.atime_sec==111);
    cursor=0;assert(vfs_path_readdir(root,&cursor,&entry)==1);
    assert(!vfs_path_stat(root,&status) && status.atime_sec==(int64_t)test_wall_seconds);
    assert(!vfs_path_utimens(file,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}));
    assert(!vfs_path_remount(&alias,MS_RDONLY|MS_STRICTATIME));
    assert(!vfs_path_read(file,0,&byte,1,&got) && got==1);
    assert(!vfs_path_stat(file,&status) && status.atime_sec==111);
    assert(!vfs_path_remount(&alias,MS_STRICTATIME));
    assert(volume->mount_flags==shared);
    uint64_t restore=saved_policy;
    if(!(restore&(MS_NOATIME|MS_RELATIME)))restore|=MS_STRICTATIME;
    assert(!vfs_path_remount(root,restore));test_wall_seconds=saved_clock;
    vfs_path_put(&alias_file);assert(!vfs_mount_unmount(ns,&alias));vfs_path_put(&alias);
    assert(!vfs_path_remove(ns,&point,true));vfs_path_put(&point);
    puts("PASS real disk atime: noatime/relatime/strictatime, nodiratime, shared readonly and alias isolation");
}

/** @brief Read a real ext inode through the production boot root attachment.
 * @param existing Borrowed manually assembled namespace, retained throughout.
 * @param volume Borrowed real ext2/ext4 instance and its unchanged raw flags.
 * @return None. Providers are fixture tmpfs instances; root lookup, read,
 * access-time metadata and journal are production code. All temporary boot
 * attachments retire before restoring fixture roles and wall clock.
 */
static void initial_disk_root_access(struct vfs_namespace *existing,struct storage_volume *volume)
{
    static const char *directories[]={"/dev","/proc","/sys"};
    for(size_t i=0;i<sizeof(directories)/sizeof(directories[0]);++i)
        assert(!vfs_kernel_mkdir(existing,directories[i],0755));
    assert(!(volume->mount_flags&(MS_NOATIME|MS_RELATIME|MS_STRICTATIME)));
    uint64_t original_flags=volume->mount_flags,saved_clock=test_wall_seconds;
    struct vfs_path existing_root={0};assert(!vfs_namespace_root(existing,&existing_root));
    uint64_t existing_policy=vfs_path_mount_flags(&existing_root);
    struct storage_volume saved_boot=g_volumes[STORAGE_VOLUME_BOOT];
    g_volumes[STORAGE_VOLUME_BOOT]=(struct storage_volume){0};
    for(unsigned slot=4;slot<=5;++slot) {
        assert(!g_volumes[slot].ready);
        struct tmpfs_super *fs=NULL;assert(!tmpfs_new(slot,0,"size=0,nr_inodes=0",0,0,&fs));
        g_volumes[slot]=(struct storage_volume){.volume_id=slot,.kind=STORAGE_VOLUME_ANONYMOUS,
            .ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,.tmpfs=fs};
    }
    assert(!g_volumes[3].ready && !storage_namespace_bootstrap());
    struct vfs_namespace *ns=vfs_system_namespace();assert(ns);
    struct vfs_path root={0},file={0};assert(!vfs_namespace_root(ns,&root));
    assert(vfs_path_context(&root)==volume && (vfs_path_mount_flags(&root)&MS_RELATIME));
    struct linux_statfs_abi filesystem;assert(!vfs_path_statfs(&root,&filesystem));
    assert(filesystem.f_flags&LINUX_ST_RELATIME);
    assert(!vfs_path_lookup(ns,&root,&root,"/kept/file",0,&file));
    int64_t initial=(int64_t)test_wall_seconds+1;
    assert(!vfs_path_utimens(&file,&(struct linux_timespec){initial,0},&(struct linux_timespec){1,0}));
    for(unsigned second=2;second<5;++second) {
        test_wall_seconds=saved_clock+second;
        char data[8]={0};uint32_t got;struct linux_stat_abi status;
        assert(!vfs_path_read(&file,0,data,sizeof(data),&got) && got==sizeof(data) && !memcmp(data,"retained",8));
        assert(!vfs_path_stat(&file,&status) && status.atime_sec==initial);
    }
    assert(volume->mount_flags==original_flags);
    assert(vfs_path_mount_flags(&existing_root)==existing_policy);vfs_path_put(&existing_root);
    vfs_path_put(&file);vfs_path_put(&root);assert(!vfs_namespace_destroy(ns));
    initial_runtime_retired();
    for(unsigned slot=4;slot<=5;++slot) {
        assert(g_volumes[slot].ready && g_volumes[slot].tmpfs && !storage_inode_volume_busy(slot));
        tmpfs_destroy(g_volumes[slot].tmpfs);g_volumes[slot]=(struct storage_volume){0};
    }
    g_volumes[STORAGE_VOLUME_BOOT]=saved_boot;test_wall_seconds=saved_clock;
    for(size_t i=0;i<sizeof(directories)/sizeof(directories[0]);++i)
        assert(!storage_ext4_ops.rmdir(volume,directories[i]));
    puts("PASS real ext boot root defaults to relatime without repeated cross-second atime changes or shared-volume mutation");
}

static void ext_family(const char *input,const char *output)
{
    load_volume(input,0);
    struct storage_volume *volume=&g_volumes[0];
    runtime_block_mount_api(test_memory_bytes(volume), (uint32_t)(test_memory_length(volume)/512),
        volume->filesystem==STORAGE_FILESYSTEM_EXT4 ? "ext4" : "ext2");
    assert(!storage_ext4_ops.mkdir(volume,"/kept"));
    struct storage_node created;
    assert(!storage_ext4_ops.create(volume,"/kept/file",0100644,1000,1000,&created));
    uint32_t got=0;
    assert(!storage_ext4_ops.write(volume,&created,0,"retained",8,&got) && got==8);
    assert(!storage_ext4_ops.symlink(volume,"kept/file","/link"));
    struct vfs_mount *mount=NULL;struct vfs_namespace ns={0};
    assert(!storage_create_vfs_mount(volume,NULL,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    struct vfs_path root={0},directory={0},file={0},link={0};
    assert(!vfs_namespace_root(&ns,&root));
    real_mount_description(&ns,&root,volume->filesystem==STORAGE_FILESYSTEM_EXT4 ? "ext4" : "ext2","rw");
    const char *existing_names[]={"legacy-char","wide-existing-block"};
    const uint32_t existing_types[]={LINUX_S_IFCHR,LINUX_S_IFBLK};
    const uint32_t existing_devices[]={0x103,0xabcabcde};
    struct vfs_path device={0};struct linux_stat_abi device_status;
    for(unsigned i=0;i<2;++i) {
        assert(!vfs_path_lookup_child(&root,existing_names[i],&device));
        assert(!vfs_path_stat(&device,&device_status));
        assert((device_status.st_mode&LINUX_S_IFMT)==existing_types[i] &&
               device_status.st_rdev==existing_devices[i]);
        assert((vfs_path_node(&device)->flags&(STORAGE_NODE_FLAG_DEV_NODE|STORAGE_NODE_FLAG_RDEV))==
               (STORAGE_NODE_FLAG_DEV_NODE|STORAGE_NODE_FLAG_RDEV));
        vfs_path_put(&device);
    }
    const char *new_names[]={"new-wide-char","new-wide-block"};
    const struct reliefos_permissions device_mode={0640,1901,2901};
    for(unsigned i=0;i<2;++i) {
        assert(!vfs_path_create_device(&root,new_names[i],existing_types[i],&device_mode,0xabcabcde,&device));
        assert(!vfs_path_stat(&device,&device_status));
        assert(device_status.st_mode==(existing_types[i]|0640) && device_status.st_uid==1901 &&
               device_status.st_gid==2901 && device_status.st_rdev==0xabcabcde);
        vfs_path_put(&device);
    }
    create_held_file(&root,true);
    assert(!vfs_path_lookup(&ns,&root,&root,"kept",VFS_LOOKUP_FOLLOW,&directory));
    assert(!vfs_path_lookup(&ns,&root,&directory,"file",VFS_LOOKUP_FOLLOW,&file));
    assert(!vfs_path_lookup(&ns,&root,&root,"link",VFS_LOOKUP_FOLLOW,&link));
    assert(vfs_path_equal(&file,&link));vfs_path_put(&link);
    if(volume->filesystem==STORAGE_FILESYSTEM_EXT4) {
        metadata_commit_reads=metadata_resumable_reads=0;
        storage_set_io_async_context(true);assert(storage_async_can_yield());
        uint64_t epoch=storage_metadata_generation();metadata_async_read_probe=true;
        int rc=vfs_path_utimens(&file,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0});metadata_async_read_probe=false;
        assert(!rc && !volume->read_only_reason && !volume->ext4.fs_error);
        assert(metadata_commit_reads && !metadata_resumable_reads);
        assert(storage_io_async_context && storage_io_write_started && storage_metadata_generation()!=epoch);
        storage_set_io_async_context(false);
        struct linux_stat_abi status;assert(!vfs_path_stat(&file,&status));
        assert(status.atime_sec==111 && status.mtime_sec==222);
        puts("PASS real ext4 metadata admission cannot yield during prior-journal commit or latch false readonly");
    }
    disk_access_policy(&ns,&root,&file,volume);
    initial_disk_root_access(&ns,volume);
    writer_leases(vfs_path_node(&file));
    assert(!storage_ext4_ops.unlink(volume,"/kept/file"));
    char content[16]={0};
    assert(!vfs_path_read(&file,0,content,8,&got));
    assert(got==8 && !memcmp(content,"retained",8));
    assert(!storage_ext4_ops.rmdir(volume,"/kept"));
    assert(!vfs_path_lookup(&ns,&root,&directory,".",VFS_LOOKUP_FOLLOW,&link));
    assert(vfs_path_equal(&link,&directory));vfs_path_put(&link);
    vfs_path_put(&file);vfs_path_put(&directory);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && !storage_inode_volume_busy(0));
    assert(!storage_ext4_ops.unlink(volume,"/link"));
    assert(!storage_sync_volume(0));
    FILE *result=fopen(output,"wb");assert(result);
    assert(fwrite(test_memory_bytes(volume),1,test_memory_length(volume),result)==test_memory_length(volume));
    assert(!fclose(result));
    storage_ext4_journal_close(volume);test_memory_release(volume);
    *volume=(struct storage_volume){0};storage_cache_invalidate();
    load_volume(output,0);
    assert(!storage_create_vfs_mount(volume,NULL,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));
    for(unsigned i=0;i<2;++i) {
        assert(!vfs_path_lookup_child(&root,new_names[i],&device));
        assert(!vfs_path_stat(&device,&device_status));
        assert(device_status.st_mode==(existing_types[i]|0640) && device_status.st_uid==1901 &&
               device_status.st_gid==2901 && device_status.st_rdev==0xabcabcde);
        vfs_path_put(&device);
    }
    vfs_path_put(&root);assert(!vfs_namespace_destroy(&ns) && !storage_inode_volume_busy(0));
    storage_ext4_journal_close(volume);test_memory_release(volume);
    *volume=(struct storage_volume){0};storage_cache_invalidate();
    puts("PASS real ext-family device inodes: legacy and wide rdev reads, creation and reload");
    puts("PASS real ext-family mount backend: inode-relative namei, native symlinks and held-unlink/removed-directory lifetime");
}

static void device_mount_objects(struct vfs_namespace *ns,const struct vfs_path *root,struct tmpfs_super *fs)
{
    assert(!tmpfs_create(fs,"/devices",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/moved-devices",LINUX_S_IFDIR|0755,NULL,NULL));
    struct vfs_path point={0},destination={0},mounted={0},file={0},input={0},shm={0};
    assert(!vfs_path_lookup(ns,root,root,"devices",0,&point));
    assert(!vfs_path_lookup(ns,root,root,"moved-devices",0,&destination));
    uint8_t saved=g_devfs_enabled;g_devfs_enabled=0;
    struct vfs_mount *device=NULL;assert(!devfs_create_vfs_mount(&device));
    assert(!vfs_mount_attach(ns,device,&point));vfs_mount_put(device);
    assert(!vfs_path_lookup(ns,root,root,"/devices",0,&mounted));
    assert(!vfs_path_lookup(ns,root,root,"/devices/null",0,&file));
    assert(vfs_path_node(&file)->type==RELIEFOS_FS_TYPE_DEVICE &&
        vfs_path_node(&file)->first_cluster==STORAGE_DEV_KIND_NULL);
    struct reliefos_permissions mode;
    assert(!vfs_path_permissions(&file,&mode,false) && mode.mode==0666);
    mode=(struct reliefos_permissions){0600,1200,1300};
    assert(!vfs_path_permissions(&file,&mode,true));
    mode=(struct reliefos_permissions){0};
    assert(!vfs_path_permissions(&file,&mode,false) && mode.mode==0600 && mode.uid==1200 && mode.gid==1300);
    assert(!vfs_path_lookup(ns,root,root,"/devices/input/mouse",0,&input));
    assert(vfs_path_node(&input)->first_cluster==STORAGE_DEV_KIND_MOUSE);
    assert(!vfs_path_lookup(ns,root,root,"/devices/shm",0,&shm));
    assert(vfs_path_node(&shm)->type==RELIEFOS_FS_TYPE_DIR);
    uint64_t cursor=0;struct reliefos_dir_entry entry;bool found_null=false,found_shm=false;int rc;
    while((rc=vfs_path_readdir(&mounted,&cursor,&entry))>0) {
        if(!strcmp(entry.name,"null"))found_null=true;
        if(!strcmp(entry.name,"shm"))found_shm=true;
    }
    assert(!rc && found_null && found_shm);
    assert(!vfs_mount_move(ns,&mounted,&destination));
    struct vfs_path second={0};assert(!vfs_path_lookup(ns,root,root,"/moved-devices/null",0,&second));
    assert(vfs_path_equal(&second,&file));vfs_path_put(&second);
    vfs_path_put(&file);vfs_path_put(&input);vfs_path_put(&shm);
    assert(!vfs_mount_unmount(ns,&mounted));vfs_path_put(&mounted);
    vfs_path_put(&point);vfs_path_put(&destination);g_devfs_enabled=saved;
    puts("PASS real devfs mount: independent attachment/flag, null/input/shm nodes, directory iteration and MS_MOVE");
}

/** @brief Keep many isolated tmpfs backends alive without borrowing disk slots. */
static void runtime_tmpfs_capacity(void)
{
    enum { count = STORAGE_MAX_VOLUMES + 12 };
    struct vfs_path roots[count] = {0}, files[count] = {0};
    uint64_t devices[count] = {0};
    unsigned disk_slots = 0;
    for (unsigned i = STORAGE_VOLUME_DYNAMIC_FIRST; i < STORAGE_MAX_VOLUMES; ++i)
        disk_slots += g_volumes[i].ready;
    for (unsigned i = 0; i < count; ++i) {
        struct vfs_mount *mount = NULL;
        assert(!storage_new_tmpfs_mount("private", MS_NOSUID, NULL, 0, 0, &mount));
        assert(!vfs_mount_detached_root(mount, &roots[i]));
        struct linux_stat_abi st;
        assert(!vfs_path_stat(&roots[i], &st));
        assert(st.st_dev && st.st_dev == mount->device && !(st.st_dev & 0xfff00u));
        devices[i] = st.st_dev;
        for (unsigned j = 0; j < i; ++j)
            assert(devices[i] != devices[j]);
        vfs_mount_put(mount);

        struct reliefos_permissions mode = {0600, 0, 0};
        assert(!vfs_path_new_file(&roots[i], "same-name", &mode, &files[i]));
        uint32_t bytes = 0; unsigned char value = i;
        assert(!vfs_path_write(&files[i], 0, &value, 1, &bytes) && bytes == 1);
    }
    unsigned used = 0;
    for (unsigned i = STORAGE_VOLUME_DYNAMIC_FIRST; i < STORAGE_MAX_VOLUMES; ++i)
        used += g_volumes[i].ready;
    assert(disk_slots == used);
    for (unsigned i = 0; i < count; ++i) {
        const struct storage_node *node = vfs_path_node(&files[i]);
        uint64_t flags = 0;
        assert(!storage_node_mount_flags(node, &flags) && (flags & MS_NOSUID));
        assert(storage_volume_device(node->volume_id) == devices[i]);
        assert(!vfs_path_sync(&files[i], true, false));

        unsigned char value = 0; uint32_t bytes = 0;
        assert(!vfs_path_read(&files[i], 0, &value, 1, &bytes) && bytes == 1 && value == i);
        struct linux_stat_abi st;
        assert(!vfs_path_stat(&files[i], &st) && st.st_dev == devices[i]);
        uint32_t id = node->volume_id;
        vfs_path_put(&files[i]);
        vfs_path_put(&roots[i]);
        assert(!storage_volume_device(id) && storage_sync_volume(id) == -ENODEV);
    }
    struct vfs_mount *replacement = NULL;
    assert(!storage_new_tmpfs_mount("replacement", 0, NULL, 0, 0, &replacement));
    assert(replacement->device == devices[0]); /* the now-retired ID is reusable */
    vfs_mount_put(replacement);
    puts("PASS runtime tmpfs capacity: independent identities and data, disk slots untouched, final release");
}

/* Runtime backends belong to graph attachments. No target pathname is stored
 * in the volume, and a bare inode writer/root pin must also prevent teardown. */
static void runtime_mount_objects(struct vfs_namespace *ns,const struct vfs_path *root,struct tmpfs_super *fs)
{
    assert(!tmpfs_create(fs,"/runtime-source",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/runtime-destination",LINUX_S_IFDIR|0755,NULL,NULL));
    struct vfs_path point={0},destination={0},mounted={0},file={0};
    assert(!vfs_path_lookup(ns,root,root,"runtime-source",0,&point));
    assert(!vfs_path_lookup(ns,root,root,"runtime-destination",0,&destination));
    struct vfs_mount *mount=NULL;
    unsigned before=0;for(unsigned i=0;i<STORAGE_MAX_VOLUMES;++i)before+=g_volumes[i].ready;
    assert(storage_new_tmpfs_mount("invalid",MS_BIND,NULL,0,0,&mount)==-EOPNOTSUPP && !mount);
    assert(storage_new_tmpfs_mount("invalid",0,"unknown=1",0,0,&mount)==-EINVAL && !mount);
    char long_source[VFS_PATH_MAX+1];memset(long_source,'s',sizeof(long_source)-1);long_source[sizeof(long_source)-1]=0;
    assert(storage_new_tmpfs_mount(long_source,0,NULL,0,0,&mount)==-ENAMETOOLONG && !mount);
    for(int budget=0;budget<12;++budget) {
        test_fail_heap_after=budget;
        int rc=storage_new_tmpfs_mount("runtime",MS_NOSUID|MS_NODEV,"size=8192,nr_inodes=16,mode=0750",1700,2700,&mount);
        test_fail_heap_after=-1;
        if(rc)assert(rc==-ENOMEM && !mount);
        else {assert(mount);vfs_mount_put(mount);mount=NULL;}
        unsigned after=0;for(unsigned i=0;i<STORAGE_MAX_VOLUMES;++i)after+=g_volumes[i].ready;
        assert(after==before && !storage_mounted_volume(STORAGE_RUNTIME_TMPFS_FIRST));
    }
    assert(!storage_new_tmpfs_mount("runtime source",MS_NOSUID|MS_NODEV,"size=8192,nr_inodes=16,mode=0750",1700,2700,&mount));
    assert(!vfs_mount_attach(ns,mount,&point));vfs_mount_put(mount);
    assert(!vfs_path_lookup(ns,root,root,"runtime-source",0,&mounted));
    struct storage_volume *volume=vfs_path_context(&mounted);
    assert(volume && volume->ready);
    struct reliefos_permissions mode={0};assert(!vfs_path_permissions(&mounted,&mode,false));
    assert(mode.mode==0750 && mode.uid==1700 && mode.gid==2700);
    mode=(struct reliefos_permissions){0600,1700,2700};
    assert(!vfs_path_new_file(&mounted,"held",&mode,&file));
    struct storage_inode_ref *writer=NULL;assert(!storage_inode_get(vfs_path_node(&file),&writer));
    assert(!storage_inode_write_get(writer));
    assert(vfs_path_remount(&mounted,MS_RDONLY|MS_NOSUID|MS_NODEV)==-EBUSY);
    assert(!(vfs_path_mount_flags(&mounted)&MS_RDONLY));
    storage_inode_write_put(writer);assert(!storage_inode_put(writer));
    assert(!vfs_path_remount(&mounted,MS_RDONLY|MS_NOSUID|MS_NODEV));
    uint32_t written=99;
    assert(vfs_path_write(&file,0,"x",1,&written)==-EROFS && !written);
    assert(vfs_path_create_device(&mounted,"readonly-device",LINUX_S_IFCHR,&mode,0x103,NULL)==-EROFS);
    /* The backend's original held physical identity still governs remounts,
     * including after disconnect; reject before changing either policy. */
    struct block_device_registration physical={.info={.device=block_device_allocate_number(false),
        .blocks=8,.block_size=512,.max_blocks=1,.flags=BLOCK_DEVICE_READ_ONLY},
        .operations=&lookup_block_ops,.context=&lookup_completed_port};
    assert(!register_block_device(&physical));
    assert(!block_device_get(physical.info.device,&volume->device_ref));
    uint64_t old_policy=vfs_path_mount_flags(&mounted),old_shared=volume->mount_flags;
    assert(vfs_path_remount(&mounted,MS_NOEXEC)==-EROFS);
    assert(vfs_path_mount_flags(&mounted)==old_policy && volume->mount_flags==old_shared);
    assert(!disconnect_block_device(&physical));
    assert(vfs_path_remount(&mounted,MS_NOEXEC)==-EROFS);
    assert(vfs_path_mount_flags(&mounted)==old_policy && volume->mount_flags==old_shared);
    block_device_put(&volume->device_ref);assert(!unregister_block_device(&physical));
    assert(!vfs_path_remount(&mounted,MS_NOSUID|MS_NODEV|MS_NOEXEC));
    assert(!vfs_path_write(&file,0,"kept",4,&written) && written==4);
    assert(vfs_path_remount(&file,0)==-EINVAL);
    assert(vfs_path_remount(&mounted,MS_BIND)==-EOPNOTSUPP);
    assert(!vfs_mount_move(ns,&mounted,&destination));
    char table[2048];uint32_t count=0;
    assert(!vfs_read_mount_table(ns,root,false,0,table,sizeof(table)-1,&count));table[count]=0;
    assert(strstr(table,"runtime\\040source /runtime-destination tmpfs rw,nosuid,nodev,noexec 0 0\n"));
    assert(vfs_mount_unmount(ns,&mounted)==-EBUSY);vfs_path_put(&file);
    struct storage_inode_ref *root_pin=NULL;
    assert(!storage_inode_get(vfs_path_node(&mounted),&root_pin));
    assert(vfs_mount_unmount(ns,&mounted)==-EBUSY);assert(!storage_inode_put(root_pin));
    assert(!vfs_path_sync(&mounted,true,false));
    assert(!vfs_mount_unmount(ns,&mounted));
    uint32_t id=volume->volume_id;
    assert(volume->ready); /* final held path still owns the detached backend */
    vfs_path_put(&mounted);assert(!storage_mounted_volume(id));
    vfs_path_put(&point);vfs_path_put(&destination);
    puts("PASS owned runtime tmpfs mounts: allocation rollback, root credentials, held writer/raw-inode busy checks, remount, MS_MOVE and final backend release");
}

/* Test the real storage finish/discard path, not only a synthetic backend's
 * callback. A detached final mount must not abandon a retained raw inode or
 * lose the backing context after a controller flush failure. */
/** @brief Keep a runtime ID reserved until VFS finish and the final put succeed. */
static void runtime_failed_teardown(void)
{
    for(unsigned mode=0;mode<3;++mode) {
        struct vfs_mount *mount=NULL,*revived=NULL;struct storage_inode_ref *pin=NULL;
        assert(!storage_new_tmpfs_mount("retirement",0,NULL,1700,2700,&mount));
        struct storage_volume *volume=mount->context;uint32_t slot=volume->volume_id;
        if(mode!=1)assert(!storage_inode_get(&mount->root->node,&pin) && pin);
        else {
            /* The RAM inode provider stays real; only its final device-flush
             * boundary is faulted, with no hardware access. */
            retirement_registration.info.device=block_device_allocate_number(false);
            assert(!register_block_device(&retirement_registration));
            assert(!block_device_get(retirement_registration.info.device,&volume->device_ref));
            retirement_flush_failure=true;retirement_flush_calls=0;
        }
        test_fail_heap_after=0;vfs_mount_put(mount);test_fail_heap_after=-1;
        assert(volume->ready && volume->vfs_mounts==1);
        assert(!vfs_reclaim_mounts(8) && volume->ready && volume->vfs_mounts==1);
        if(mode==1)assert(retirement_flush_calls==2);
        if(mode==2) {
            assert(!storage_create_vfs_mount(volume,NULL,&revived) && volume->vfs_mounts==2);
            assert(vfs_reclaim_mounts(8)==1 && volume->ready && volume->vfs_mounts==1);
            assert(!storage_inode_put(pin));pin=NULL;vfs_mount_put(revived);
        } else {
            struct vfs_mount *unrelated=NULL;
            assert(!storage_new_tmpfs_mount("other",0,NULL,1700,2700,&unrelated));
            assert(((struct storage_volume *)unrelated->context)->volume_id!=slot);vfs_mount_put(unrelated);
            if(pin){assert(!storage_inode_put(pin));pin=NULL;}
            retirement_flush_failure=false;
            assert(vfs_reclaim_mounts(8)==1);
            if(mode==1)assert(retirement_flush_calls==3);
        }
        assert(!storage_mounted_volume(slot) && !vfs_reclaim_mounts(8));
        if(mode==1)assert(!unregister_block_device(&retirement_registration));
    }
    puts("PASS actual backend deferred teardown: raw-inode wait, failed device flush, no allocation, slot retention, revived membership and final retry");
}

/** @brief Exercise access, failed publication and final lifetime of a detached mount. */
static void runtime_detached_mount(struct vfs_namespace *ns,const struct vfs_path *root)
{
    struct vfs_mount *mount=NULL;
    struct vfs_path detached={0},file={0},found={0},point={0},mounted={0};
    assert(!storage_new_tmpfs_mount("detached",MS_NOSUID,
        "size=8192,nr_inodes=16,mode=0700",1000,1000,&mount));
    uint32_t id=mount->root->node.volume_id;
    struct vfs_path private_root={mount,mount->root};
    assert(vfs_path_lookup(ns,root,&private_root,".",0,&found)==-EXDEV);
    assert(!vfs_mount_detached_root(mount,&detached));
    assert(vfs_mount_set_flags(mount,0)==-EBUSY);
    assert(vfs_mount_describe(mount,"changed","tmpfs",0)==-EBUSY);
    assert(!vfs_path_lookup(ns,root,&detached,".",0,&found));
    assert(vfs_path_equal(&detached,&found));vfs_path_put(&found);
    struct reliefos_permissions mode={0600,1000,1000};
    assert(!vfs_path_new_file(&detached,"credential",&mode,&file));
    assert(!vfs_path_lookup(ns,root,&detached,"credential",0,&found));
    assert(vfs_path_equal(&file,&found));vfs_path_put(&found);
    char name[64];
    assert(!vfs_path_format_link(NULL,NULL,&file,name,sizeof(name)) && !strcmp(name,"/credential"));
    assert(!vfs_path_getcwd(ns,root,&detached,name,sizeof(name)) && !strcmp(name,"(unreachable)/"));
    assert(vfs_path_remount_options(&detached,MS_RDONLY|MS_NOSUID,"size=invalid")==-EINVAL);
    assert(!(vfs_path_mount_flags(&detached)&MS_RDONLY));
    struct storage_inode_ref *writer=NULL;
    assert(!storage_inode_get(vfs_path_node(&file),&writer));
    assert(!storage_inode_write_get(writer));
    assert(vfs_path_remount(&detached,MS_RDONLY|MS_NOSUID)==-EBUSY);
    storage_inode_write_put(writer);assert(!storage_inode_put(writer));
    assert(!vfs_path_remount(&detached,MS_RDONLY|MS_NOSUID));
    uint32_t written=0;
    assert(vfs_path_write(&file,0,"x",1,&written)==-EROFS && !written);
    assert(!vfs_path_lookup(ns,root,root,"/mnt/old",0,&point));
    assert(vfs_mount_attach(ns,mount,&point)==-ENOTDIR);
    vfs_path_put(&point);
    assert(!vfs_path_lookup(ns,root,&detached,"credential",0,&found));
    vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,"/runtime-source",0,&point));
    assert(!vfs_mount_attach(ns,mount,&point));
    assert(vfs_mount_detached_root(mount,&found)==-EBUSY);
    vfs_mount_put(mount);
    assert(!vfs_path_lookup(ns,root,root,"/runtime-source",0,&mounted));
    assert(vfs_path_equal(&mounted,&detached));
    assert(vfs_path_mount_flags(&mounted)&MS_RDONLY);
    vfs_path_put(&file);vfs_path_put(&detached);
    assert(!vfs_mount_unmount(ns,&mounted));
    vfs_path_put(&mounted);vfs_path_put(&point);
    assert(!storage_mounted_volume(id));
    puts("PASS detached tmpfs access: reconfigure rollback, failed attachment, publication and final release");
}

/* Linux keeps nosuid/nodev/noexec/atime on each attachment while the backing
 * filesystem and its readonly state are shared. Two real mounts of one tmpfs
 * context must not change each other's policy when one is remounted. */
static void runtime_attachment_policies(struct vfs_namespace *ns,const struct vfs_path *root)
{
    struct vfs_path a={0},b={0},one={0},two={0},file={0},alias={0};
    assert(!vfs_path_lookup(ns,root,root,"runtime-source",0,&a));
    assert(!vfs_path_lookup(ns,root,root,"runtime-destination",0,&b));
    struct vfs_mount *first=NULL,*second=NULL;
    assert(!storage_new_tmpfs_mount("policy",MS_NOSUID|MS_NODEV|MS_RELATIME,NULL,1700,2700,&first));
    struct storage_volume *volume=first->context;
    uint32_t id=volume->volume_id;
    assert(!storage_create_vfs_mount(volume,NULL,&second));
    assert(!vfs_mount_set_flags(second,MS_NOEXEC|MS_NOATIME));
    assert(!vfs_mount_attach(ns,first,&a) && !vfs_mount_attach(ns,second,&b));
    vfs_mount_put(first);vfs_mount_put(second);
    assert(!vfs_path_lookup(ns,root,root,"runtime-source",0,&one));
    assert(!vfs_path_lookup(ns,root,root,"runtime-destination",0,&two));
    assert(vfs_mount_set_flags(two.mount,0)==-EBUSY);
    struct linux_statfs_abi initial;
    assert(!vfs_path_statfs(&two,&initial) &&
        (initial.f_flags&(MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_NOATIME|LINUX_ST_RELATIME))==(MS_NOEXEC|MS_NOATIME));
    struct reliefos_permissions mode={0600,1700,2700};uint32_t done=0;
    assert(!vfs_path_new_file(&one,"data",&mode,&file) && !vfs_path_write(&file,0,"kept",4,&done) && done==4);
    assert(!vfs_path_lookup(ns,root,&two,"data",0,&alias) && vfs_path_same_inode(&file,&alias));
    assert(!vfs_path_remount(&two,MS_NOEXEC|MS_NOATIME));
    assert(vfs_path_mount_flags(&one)==(MS_NOSUID|MS_NODEV|MS_RELATIME));
    assert(vfs_path_mount_flags(&two)==(MS_NOEXEC|MS_NOATIME));
    struct linux_statfs_abi left,right;
    assert(!vfs_path_statfs(&one,&left) && !vfs_path_statfs(&two,&right));
    assert((left.f_flags&(MS_NOSUID|MS_NODEV|MS_NOEXEC|LINUX_ST_RELATIME))==
        (MS_NOSUID|MS_NODEV|LINUX_ST_RELATIME));
    assert((right.f_flags&(MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_NOATIME|LINUX_ST_RELATIME))==(MS_NOEXEC|MS_NOATIME));
    assert(!vfs_path_utimens(&file,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}));char bytes[8]={0};struct linux_stat_abi status;
    assert(!vfs_path_read(&alias,0,bytes,sizeof(bytes),&done) && done==4 && !memcmp(bytes,"kept",4));
    assert(!vfs_path_stat(&file,&status) && status.atime_sec==111);
    assert(!vfs_path_read(&file,0,bytes,sizeof(bytes),&done) && done==4);
    assert(!vfs_path_stat(&alias,&status) && status.atime_sec==1800000000);
    assert(!vfs_path_utimens(&one,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}));
    uint64_t cookie=0;struct reliefos_dir_entry entry;
    assert(vfs_path_readdir(&two,&cookie,&entry)==1 && !vfs_path_stat(&one,&status) && status.atime_sec==111);
    cookie=0;assert(vfs_path_readdir(&one,&cookie,&entry)==1 && !vfs_path_stat(&two,&status) && status.atime_sec==1800000000);
    assert(!vfs_path_remount(&two,MS_NOEXEC|MS_NODIRATIME|MS_RELATIME));
    assert(!vfs_path_utimens(&one,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}));cookie=0;
    assert(vfs_path_readdir(&two,&cookie,&entry)==1 && !vfs_path_stat(&one,&status) && status.atime_sec==111);
    assert(!vfs_path_utimens(&file,&(struct linux_timespec){111,0},&(struct linux_timespec){222,0}) && !vfs_path_read(&alias,0,bytes,sizeof(bytes),&done));
    assert(!vfs_path_stat(&file,&status) && status.atime_sec==1800000000);
    assert(!vfs_path_remount(&two,MS_NOEXEC|MS_STRICTATIME|MS_NOATIME|MS_RELATIME|MS_NODIRATIME));
    assert(vfs_path_mount_flags(&two)==(MS_NOEXEC|MS_NODIRATIME));
    assert(!vfs_path_remount(&two,MS_RDONLY|MS_NOEXEC|MS_NOATIME));
    assert(vfs_path_mount_flags(&one)==(MS_RDONLY|MS_NOSUID|MS_NODEV|MS_RELATIME));
    char table[4096];uint32_t count=0;
    assert(!vfs_read_mount_table(ns,root,true,0,table,sizeof(table)-1,&count));table[count]=0;
    assert(strstr(table," /runtime-source rw,nosuid,nodev,relatime - tmpfs policy ro\n") &&
        strstr(table," /runtime-destination ro,noexec,noatime - tmpfs tmpfs ro\n"));
    assert(vfs_path_write(&file,0,"bad",3,&done)==-EROFS && !done);
    assert(!vfs_path_remount(&two,MS_NOEXEC|MS_NOATIME));
    vfs_path_put(&file);assert(!vfs_mount_unmount(ns,&one));vfs_path_put(&one);
    assert(volume->ready && volume->vfs_mounts==1);
    assert(!vfs_path_read(&alias,0,bytes,sizeof(bytes),&done) && done==4 && !memcmp(bytes,"kept",4));
    assert(vfs_path_mount_flags(&two)==(MS_NOEXEC|MS_NOATIME));
    vfs_path_put(&alias);assert(!vfs_mount_unmount(ns,&two));vfs_path_put(&two);
    assert(!storage_mounted_volume(id));vfs_path_put(&a);vfs_path_put(&b);
    puts("PASS independent attachment policy/statfs/atime with shared readonly backing and last-mount lifetime");
}

/** @brief Invoke a mount syscall with the production lookup retry scope.
 * @param ns Borrowed mount graph. @param task Execution-owned fixture actor.
 * @param number Linux syscall number. @param a0 First syscall operand.
 * @param a1 Second syscall operand. @param a2 Third syscall operand.
 * @param a3 Fourth syscall operand. @param a4 Fifth syscall operand.
 * @return Syscall result; EAGAIN retains the scope for a later retry.
 */
static int64_t scoped_mount_call(struct vfs_namespace *ns,struct task *task,uint64_t number,
                                   uint64_t a0,uint64_t a1,uint64_t a2,uint64_t a3,uint64_t a4)
{
    struct trap_frame frame={.rax=number,.rdi=a0,.rsi=a1,.rdx=a2,.r10=a3,.r8=a4};
    task_lookup_scope_begin(task,&frame);
    int64_t rc=syscall_mount_control(ns,task,number,a0,a1,a2,a3,a4);
    if(rc!=-EAGAIN)task_lookup_scope_cancel(task);
    return rc;
}

/** @brief Mount a real registered read-only block image through fsopen and move_mount.
 * @param bytes Borrowed native filesystem image. @param sectors Image size in sectors.
 * @param type Registered filesystem name. All descriptors, devices and mounts retire.
 */
static void runtime_block_mount_api(const uint8_t *bytes, uint32_t sectors, const char *type)
{
    static const struct block_device_operations operations={.read=readonly_fat_read};
    struct readonly_fat_image image={.bytes=bytes,.sectors=sectors};
    struct block_device_registration device={.info={.device=block_device_allocate_number(false),
        .blocks=sectors,.block_size=512,.max_blocks=128,.flags=BLOCK_DEVICE_READ_ONLY,
        .transport=BLOCK_TRANSPORT_USB},.operations=&operations,.context=&image};
    assert(!register_block_device(&device));
    uint32_t disk=readonly_disk_slot(device.info.device);
    struct vfs_mount *mount=NULL;
    struct vfs_namespace ns={0};
    struct vfs_path root={0},node={0};
    assert(!storage_new_tmpfs_mount("none",0,"",0,0,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));
    struct reliefos_permissions mode={0755,0,0};
    assert(!vfs_path_create_node(&root,"target",LINUX_S_IFDIR,&mode,NULL,&node));vfs_path_put(&node);
    assert(!vfs_path_create_device(&root,"source",LINUX_S_IFBLK,&mode,
        storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(disk,-1)),&node));vfs_path_put(&node);
    assert(!vfs_path_create_node(&root,"disk",LINUX_S_IFLNK,&mode,"source",&node));vfs_path_put(&node);
    assert(!vfs_path_create_device(&root,"character",LINUX_S_IFCHR,&mode,0x103,&node));vfs_path_put(&node);
    struct {
        char type[16],source[8],device[16],ro[4],rw[4],uid[4],value[8],unknown[16],empty[1],target[16];
    } user={"","source","/disk","ro","rw","uid","42","unknown","","/target"};
    strcpy(user.type,type);
    struct task actor={.pid=913,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(&root,&actor.fs_paths.root);vfs_path_get(&root,&actor.fs_paths.cwd);
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    sched_task_limits(&actor)->nofile.rlim_cur=0;
    assert(scoped_mount_call(&ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0)==-EMFILE);
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    int context=scoped_mount_call(&ns,&actor,__NR_fsopen,(uintptr_t)user.type,1,0,0,0);
    assert(context>=0);
    assert(scoped_mount_call(&ns,&actor,__NR_fsconfig,context,6,0,0,0)==-EINVAL);
    assert(!scoped_mount_call(&ns,&actor,__NR_fsconfig,context,1,(uintptr_t)user.source,(uintptr_t)user.device,0));
    assert(scoped_mount_call(&ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.device,0)==-EINVAL);
    assert(scoped_mount_call(&ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.unknown,0,0)==-EINVAL);
    if(!strcmp(type,"vfat") || !strcmp(type,"exfat"))
        assert(!scoped_mount_call(&ns,&actor,__NR_fsconfig,context,1,(uintptr_t)user.uid,(uintptr_t)user.value,0));
    /* A read-only transport rejects rw; the same context can then be retried ro. */
    assert(scoped_mount_call(&ns,&actor,__NR_fsconfig,context,6,0,0,0)==-EROFS);
    assert(!scoped_mount_call(&ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.ro,0,0));
    test_fail_heap_after=0;
    assert(scoped_mount_call(&ns,&actor,__NR_fsconfig,context,6,0,0,0)==-ENOMEM);
    test_fail_heap_after=-1;
    bool journaled=!strcmp(type,"ext4");
    if(journaled) {
        mount_journal_read_probe=true;
        mount_journal_reads=0;
        storage_set_io_async_context(true);
    }
    assert(!scoped_mount_call(&ns,&actor,__NR_fsconfig,context,6,0,0,0));
    if(journaled) {
        assert(mount_journal_reads && storage_async_can_yield());
        mount_journal_read_probe=false;
        storage_set_io_async_context(false);
    }
    sched_task_limits(&actor)->nofile.rlim_cur=0;
    assert(scoped_mount_call(&ns,&actor,__NR_fsmount,context,0,0,0,0)==-EMFILE);
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    int fd=scoped_mount_call(&ns,&actor,__NR_fsmount,context,1,0,0,0);
    assert(fd>=0);
    struct task_file *file=task_file_for_fd(&actor,fd);
    struct linux_statfs_abi status;
    assert(!vfs_path_statfs(&file->path_ref,&status) && (status.f_flags&LINUX_ST_RDONLY));
    assert(!strcmp(file->path_ref.mount->source,"/disk"));
    if(journaled) {
        const struct storage_volume *mounted=vfs_path_context(&file->path_ref);
        assert(mounted && !mounted->read_only_reason && mounted->ext4.journal);
        puts("PASS ext4 fsconfig: no false journal corruption under resumable transport");
    }
    if(!strcmp(type,"vfat") || !strcmp(type,"exfat")) {
        struct reliefos_permissions permissions;
        assert(!vfs_path_permissions(&file->path_ref,&permissions,false) && permissions.uid==42);
    }
    assert(!scoped_mount_call(&ns,&actor,__NR_move_mount,fd,(uintptr_t)user.empty,
        (uint32_t)LINUX_AT_FDCWD,(uintptr_t)user.target,4));
    task_discard_file_fd(&actor,context);task_discard_file_fd(&actor,fd);
    assert(!scoped_mount_call(&ns,&actor,LINUX_SYS_UMOUNT2,(uintptr_t)user.target,0,0,0,0));
    context=scoped_mount_call(&ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0);
    assert(context>=0);
    strcpy(user.device,"/character");
    assert(!scoped_mount_call(&ns,&actor,__NR_fsconfig,context,1,(uintptr_t)user.source,(uintptr_t)user.device,0));
    assert(scoped_mount_call(&ns,&actor,__NR_fsconfig,context,6,0,0,0)==-ENOTBLK);
    task_discard_file_fd(&actor,context);
    lookup_user_base=lookup_user_bytes=0;
    sched_task_fs_release(&actor);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    while(vfs_reclaim_pending())vfs_reclaim_mounts(UINT32_MAX);
    assert(!unregister_block_device(&device));
    printf("PASS %s filesystem context: real block source, symlink, options, readonly, retries and lifetime\n",type);
}

/** @brief Exercise openat on the original directory after CLONE_NEWNS.
 * @param ns Borrowed original mount namespace. @param root Retained root.
 * @param fs Original writable tmpfs, used to stage the test directories.
 */
static void runtime_retained_dirfd(struct vfs_namespace *ns,const struct vfs_path *root,
                                  struct tmpfs_super *fs)
{
    struct {
        char base[24],file[8],absolute[32],escape[8],local[12],protected[12],covered[24];
    } user={"/retained-dirfd","entry","/retained-dirfd/cover/entry","..","/../entry",
            "locked/.","cover/entry"};
    assert(!tmpfs_create(fs,user.base,LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/retained-dirfd/entry",LINUX_S_IFREG|0644,NULL,NULL));
    assert(!tmpfs_create(fs,"/retained-dirfd/cover",LINUX_S_IFDIR|0755,NULL,NULL));
    struct vfs_path original={0},point={0},child={0};
    struct reliefos_permissions mode={0700,0,0};
    assert(!vfs_path_lookup(ns,root,root,user.base,0,&original));
    assert(!vfs_path_create_node(&original,"locked",LINUX_S_IFDIR,&mode,NULL,NULL));
    assert(!vfs_path_lookup_child(&original,"cover",&point));

    struct task actor={.pid=913,.fsuid=1000,.fsgid=1000};
    assert(!sched_task_fs_start(&actor,ns));
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    int dirfd=syscall_open_object(ns,&actor,LINUX_AT_FDCWD,(uintptr_t)user.base,LINUX_O_PATH,0);
    assert(dirfd>=0);
    assert(!sched_task_fs_unshare(&actor,true,NULL));
    struct vfs_namespace *current=sched_task_paths(&actor)->ns;
    assert(current!=ns && vfs_path_equal(&task_file_for_fd(&actor,dirfd)->path_ref,&original));
    int fd=syscall_open_object(current,&actor,dirfd,(uintptr_t)user.file,LINUX_O_PATH,0);
    assert(fd>=0 && task_file_for_fd(&actor,fd)->path_ref.mount==original.mount);
    task_discard_file_fd(&actor,fd);

    assert(syscall_open_object(current,&actor,dirfd,(uintptr_t)user.protected,LINUX_O_PATH,0)==-EACCES);
    assert(syscall_open_object_resolve(current,&actor,dirfd,(uintptr_t)user.escape,
        LINUX_O_PATH,0,VFS_LOOKUP_BENEATH)==-EXDEV);
    fd=syscall_open_object_resolve(current,&actor,dirfd,(uintptr_t)user.local,
        LINUX_O_PATH,0,VFS_LOOKUP_IN_ROOT|VFS_LOOKUP_NO_XDEV);
    assert(fd>=0 && task_file_for_fd(&actor,fd)->path_ref.mount==original.mount);
    task_discard_file_fd(&actor,fd);

    struct vfs_mount *cover=NULL;
    assert(!storage_new_tmpfs_mount("retained-dirfd",0,NULL,1000,1000,&cover));
    assert(!vfs_mount_attach(ns,cover,&point));
    vfs_mount_put(cover);
    assert(!vfs_path_lookup(ns,root,&original,"cover",0,&child));
    mode=(struct reliefos_permissions){0644,1000,1000};
    assert(!vfs_path_create_node(&child,user.file,LINUX_S_IFREG,&mode,NULL,NULL));
    assert(syscall_open_object(current,&actor,dirfd,(uintptr_t)user.absolute,LINUX_O_PATH,0)==-ENOENT);
    fd=syscall_open_object(current,&actor,dirfd,(uintptr_t)user.covered,LINUX_O_PATH,0);
    assert(fd>=0 && task_file_for_fd(&actor,fd)->path_ref.mount==child.mount);
    task_discard_file_fd(&actor,fd);
    assert(syscall_open_object_resolve(current,&actor,dirfd,(uintptr_t)user.covered,
        LINUX_O_PATH,0,VFS_LOOKUP_NO_XDEV)==-EXDEV);

    task_discard_file_fd(&actor,dirfd);
    lookup_user_base=lookup_user_bytes=0;
    sched_task_fs_release(&actor);
    assert(!vfs_mount_unmount(ns,&child));vfs_path_put(&child);
    vfs_path_put(&point);vfs_path_put(&original);
    assert(!tmpfs_unlink(fs,"/retained-dirfd/entry",false));
    assert(!tmpfs_unlink(fs,"/retained-dirfd/cover",true));
    assert(!tmpfs_unlink(fs,"/retained-dirfd/locked",true));
    assert(!tmpfs_unlink(fs,user.base,true));
    puts("PASS retained directory descriptor after mount unshare: exact attachment, DAC, covers, and scoped lookup");
}

/** @brief Check graph-owner authority through real mount syscall entry points.
 * @param ns Borrowed initial-scope graph. @param root Retained graph root.
 * @param fs Initial graph's writable tmpfs, used for fixture directories.
 */
static void runtime_mount_user_authority(struct vfs_namespace *ns,const struct vfs_path *root,
                                         struct tmpfs_super *fs)
{
    struct {char source[32],target[32],next[32],type[8],root[2];} user={
        "/userns-source","/userns-target","/userns-next","tmpfs","/"};
    assert(!tmpfs_create(fs,user.source,LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,user.target,LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,user.next,LINUX_S_IFDIR|0755,NULL,NULL));
    struct task creator={.euid=5000};
    struct user_namespace *owner=NULL;
    assert(!user_namespace_create(&creator,&owner));
    struct task actor={.pid=911,.user_ns=owner,.euid=5000,.fsuid=1000,.fsgid=1000,
        .cap_effective=1ULL<<CAP_SYS_ADMIN};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct vfs_namespace *owned=NULL;
    assert(!vfs_namespace_clone_owned(ns,owner,&actor.fs_paths.root,&actor.fs_paths.cwd,&owned));
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    uint64_t source=(uintptr_t)user.source,target=(uintptr_t)user.target,next=(uintptr_t)user.next;

    /* Local capabilities cannot modify the inherited ancestor-owned graph. */
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,UINT64_MAX,0,MS_BIND,0)==-EPERM);
    actor.cap_effective=0;
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,source,target,0,MS_BIND,0)==-EPERM);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,source,target,0,MS_MOVE,0)==-EPERM);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,0,MS_PRIVATE,0)==-EPERM);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,0,MS_BIND|MS_REMOUNT,0)==-EPERM);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,target,MNT_DETACH,0,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,source,target,0,MS_BIND,0));
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,0,MS_BIND|MS_REMOUNT|MS_RDONLY,0));
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,0,MS_PRIVATE,0));
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,target,next,0,MS_MOVE,0));

    /* An inherited backend still belongs to its original user scope. */
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,next,0,MS_REMOUNT,0)==-EPERM);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,(uintptr_t)user.root,0,0,0,0)==-EINVAL);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,(uintptr_t)user.root,MNT_DETACH,0,0,0)==-EINVAL);
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,next,0,0,0,0));
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,source,target,0,MS_BIND,0));
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,target,MNT_DETACH,0,0,0));

    lookup_user_base=lookup_user_bytes=0;
    vfs_path_put(&actor.fs_paths.cwd);vfs_path_put(&actor.fs_paths.root);
    vfs_namespace_put(owned);user_namespace_put(owner);
    assert(!tmpfs_unlink(fs,user.next,true));
    assert(!tmpfs_unlink(fs,user.target,true));
    assert(!tmpfs_unlink(fs,user.source,true));
    puts("PASS mount syscall authority: graph owner, local capabilities, inherited coverage and backend boundary");
}

/** @brief Exercise scoped backends, mapped options and transferred contexts.
 * @param ns Initial graph. @param root Retained initial root.
 * @param fs Writable initial tmpfs for fixture mountpoints.
 */
static void runtime_mount_user_backends(struct vfs_namespace *ns,const struct vfs_path *root,
                                        struct tmpfs_super *fs)
{
    struct {
        char target[32],alias[32],pts[32],tmpfs[8],devpts[8],proc[8],device[16];
        char options[96],uid[4],gid[4],value[32],empty[1],root[2];
    } user={"/userfs-target","/userfs-alias","/userfs-pts","tmpfs","devpts","proc",
            "devtmpfs","uid=1,gid=2,mode=0750","uid","gid","3","","/"};
    const char *directories[]={user.target,user.alias,user.pts};
    for(unsigned i=0;i<3;++i)assert(!tmpfs_create(fs,directories[i],LINUX_S_IFDIR|0755,NULL,NULL));
    struct task creator={.euid=5000,.cap_effective=UINT64_MAX};
    struct user_namespace *owner=NULL,*sibling=NULL;
    assert(!user_namespace_create(&creator,&owner));
    assert(!user_namespace_create(&creator,&sibling));
    for(unsigned group=0;group<2;++group) {
        struct user_namespace_file control;
        assert(!user_namespace_file_open(owner,&creator,
            group ? USER_NAMESPACE_GID_MAP : USER_NAMESPACE_UID_MAP,true,&control));
        uint32_t written=0;
        assert(!user_namespace_file_write(&control,&creator,0,"0 1000 32\n",10,&written) && written==10);
        user_namespace_file_close(&control);
    }
    struct task actor={.pid=912,.user_ns=owner,.euid=1000,.fsuid=1000,.fsgid=1000,
        .cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct vfs_namespace *owned=NULL;
    assert(!vfs_namespace_clone_owned(ns,owner,&actor.fs_paths.root,&actor.fs_paths.cwd,&owned));
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    uint64_t target=(uintptr_t)user.target,alias=(uintptr_t)user.alias,options=(uintptr_t)user.options;
    uint64_t type=(uintptr_t)user.tmpfs;

    /* The former initial-scope gate prevents this real tmpfs publication. */
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,type,0,options));
    struct vfs_path mounted={0},bound={0};
    assert(!vfs_path_lookup(owned,&actor.fs_paths.root,&actor.fs_paths.cwd,user.target,0,&mounted));
    struct reliefos_permissions permissions;
    assert(!vfs_path_permissions(&mounted,&permissions,false));
    assert(permissions.uid==1001 && permissions.gid==1002 && permissions.mode==0750);
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,target,alias,0,MS_BIND,0));
    assert(!vfs_path_lookup(owned,&actor.fs_paths.root,&actor.fs_paths.cwd,user.alias,0,&bound));
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,alias,0,MS_REMOUNT|MS_RDONLY,options));
    assert(vfs_path_mount_flags(&mounted)&MS_RDONLY);
    strcpy(user.options,"uid=32");
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,alias,0,MS_REMOUNT,options)==-EINVAL);
    assert(vfs_path_mount_flags(&bound)&MS_RDONLY);
    strcpy(user.options,"uid=0,gid=0");
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,alias,0,MS_REMOUNT,options));
    assert(!vfs_path_permissions(&mounted,&permissions,false) && permissions.uid==1001);
    struct vfs_path device={0};
    struct reliefos_permissions device_mode={0666,1000,1000};
    assert(!vfs_path_create_device(&mounted,"null",LINUX_S_IFCHR,&device_mode,0x103,&device));
    assert(task_open_device_path(&actor,&device,LINUX_O_RDWR,NULL)==-EACCES);
    vfs_path_put(&device);
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,alias,0,MS_BIND|MS_REMOUNT,0));
    assert(!vfs_path_lookup_child(&bound,"null",&device));
    assert(task_open_device_path(&actor,&device,LINUX_O_RDWR,NULL)==-EACCES);
    vfs_path_put(&device);
    vfs_path_put(&mounted);vfs_path_put(&bound);
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,alias,0,0,0,0));
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0));

    /* Invalid local IDs and allocation failures leave the mountpoint uncovered. */
    const char *invalid[]={"uid=32","gid=4294967295","uid=4294967296","uid=-1","uid=1x"};
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        strcpy(user.options,invalid[i]);
        assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,type,0,options)==-EINVAL);
    }
    strcpy(user.options,",uid=00001,,gid=2,mode=0700,");
    bool completed=false;
    for(int budget=0;budget<40 && !completed;++budget) {
        test_fail_heap_after=budget;
        int rc=scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,type,0,options);
        test_fail_heap_after=-1;
        assert(!rc || rc==-ENOMEM);
        completed=!rc;
        if(!rc)assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0));
    }
    assert(completed);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,(uintptr_t)user.proc,0,0)==-EPERM);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,(uintptr_t)user.device,0,0)==-EPERM);

    /* An independent devpts uses the caller's local uid/gid for slave metadata. */
    strcpy(user.options,"uid=3,gid=4,mode=0620,ptmxmode=0666");
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,(uintptr_t)user.pts,
        (uintptr_t)user.devpts,0,options));
    assert(!vfs_path_lookup(owned,&actor.fs_paths.root,&actor.fs_paths.cwd,"/userfs-pts/ptmx",0,&mounted));
    int master=task_open_device_path(&actor,&mounted,LINUX_O_RDWR|LINUX_O_NOCTTY,NULL);
    assert(master>=0);
    task_pty_release_entry(task_pty_fd_for_fd(&actor,master));
    uint32_t pty_id=0;
    assert(!devpts_new_pty(&mounted,actor.pid,1000,1000,&pty_id));
    assert(!vfs_path_lookup(owned,&actor.fs_paths.root,&actor.fs_paths.cwd,"/userfs-pts/0",0,&bound));
    assert(!vfs_path_permissions(&bound,&permissions,false));
    assert(permissions.uid==1003 && permissions.gid==1004 && permissions.mode==0620);
    assert(!pty_destroy(actor.pid,pty_id));vfs_path_put(&bound);vfs_path_put(&mounted);
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,(uintptr_t)user.pts,0,0,0,0));

    uint64_t references=owner->references;
    sched_task_limits(&actor)->nofile.rlim_cur=0;
    assert(scoped_mount_call(owned,&actor,__NR_fsopen,type,0,0,0,0)==-EMFILE);
    assert(owner->references==references);
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    int context=scoped_mount_call(owned,&actor,__NR_fsopen,type,0,0,0,0);
    assert(context>=0 && owner->references==references+1);
    assert(!scoped_mount_call(owned,&actor,__NR_fsconfig,context,1,(uintptr_t)user.uid,(uintptr_t)user.value,0));
    strcpy(user.value,"32");
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,1,(uintptr_t)user.gid,(uintptr_t)user.value,0)==-EINVAL);

    /* Parameters use the writer's mapping, while CREATE retains the opener scope. */
    actor.user_ns=NULL;actor.cap_effective=0;
    strcpy(user.value,"42");
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,1,(uintptr_t)user.uid,(uintptr_t)user.value,0)==-EINVAL);
    strcpy(user.value,"1005");
    assert(!scoped_mount_call(owned,&actor,__NR_fsconfig,context,1,(uintptr_t)user.gid,(uintptr_t)user.value,0));
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0)==-EPERM);
    actor.user_ns=sibling;actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0)==-EPERM);
    actor.user_ns=owner;
    assert(!scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0));
    int mountfd=scoped_mount_call(owned,&actor,__NR_fsmount,context,0,0,0,0);
    assert(mountfd>=0);
    struct task_file *file=task_file_for_fd(&actor,mountfd);
    assert(!vfs_path_permissions(&file->path_ref,&permissions,false));
    assert(permissions.uid==1003 && permissions.gid==1005);
    actor.user_ns=sibling;
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,7,0,0,0)==-EPERM);
    actor.user_ns=owner;actor.cap_effective=0;
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,7,0,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(!scoped_mount_call(owned,&actor,__NR_fsconfig,context,7,0,0,0));
    assert(!scoped_mount_call(owned,&actor,__NR_move_mount,mountfd,(uintptr_t)user.empty,
        (uint32_t)LINUX_AT_FDCWD,target,4));
    task_discard_file_fd(&actor,mountfd);task_discard_file_fd(&actor,context);
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0));

    /* proc's shared PID view still needs its initial user owner at CREATE. */
    context=scoped_mount_call(owned,&actor,__NR_fsopen,(uintptr_t)user.proc,0,0,0,0);
    assert(context>=0);
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0)==-EPERM);
    task_discard_file_fd(&actor,context);

    /* A private PID view uses its owning user namespace for both mount APIs. */
    struct tmpfs_super *proc_fixture=NULL;
    assert(!g_volumes[4].ready);
    assert(!tmpfs_new(4,0,NULL,0,0,&proc_fixture));
    g_volumes[4]=(struct storage_volume){.volume_id=4,.kind=STORAGE_VOLUME_ANONYMOUS,
        .ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,
        .tmpfs=proc_fixture};
    struct pid_namespace *private_pid=NULL,*other_pid=NULL;
    assert(!pid_namespace_create(NULL,owner,&private_pid));
    assert(!pid_namespace_create(NULL,sibling,&other_pid));
    actor.pid_ns=private_pid;
    actor.user_ns=sibling;
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,(uintptr_t)user.proc,0,0)==-EPERM);
    actor.user_ns=owner;
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,0,target,(uintptr_t)user.proc,0,0));
    assert(proc_fixture_pid_ns==private_pid);
    assert(!vfs_path_lookup(owned,&actor.fs_paths.root,&actor.fs_paths.cwd,user.target,0,&mounted));
    assert(vfs_path_user_namespace(&mounted)==owner);
    vfs_path_put(&mounted);
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0));

    uint64_t owner_refs=owner->references,pid_refs=private_pid->references;
    sched_task_limits(&actor)->nofile.rlim_cur=0;
    assert(scoped_mount_call(owned,&actor,__NR_fsopen,(uintptr_t)user.proc,0,0,0,0)==-EMFILE);
    assert(owner->references==owner_refs && private_pid->references==pid_refs);
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    test_fail_heap_after=0;
    assert(scoped_mount_call(owned,&actor,__NR_fsopen,(uintptr_t)user.proc,0,0,0,0)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(owner->references==owner_refs && private_pid->references==pid_refs);
    context=scoped_mount_call(owned,&actor,__NR_fsopen,(uintptr_t)user.proc,0,0,0,0);
    assert(context>=0 && private_pid->references==pid_refs+1);
    int duplicate=task_duplicate_file_fd(&actor,context,0,0);
    assert(duplicate>=0 && private_pid->references==pid_refs+1);
    task_discard_file_fd(&actor,context);
    context=duplicate;
    actor.pid_ns=other_pid;
    actor.user_ns=sibling;
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0)==-EPERM);
    actor.pid_ns=NULL;
    actor.user_ns=owner;
    assert(!scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0));
    assert(proc_fixture_pid_ns==private_pid);
    mountfd=scoped_mount_call(owned,&actor,__NR_fsmount,context,0,0,0,0);
    assert(mountfd>=0 && vfs_path_user_namespace(&task_file_for_fd(&actor,mountfd)->path_ref)==owner);
    task_discard_file_fd(&actor,mountfd);
    task_discard_file_fd(&actor,context);
    assert(private_pid->references==pid_refs);
    pid_namespace_put(private_pid);
    pid_namespace_put(other_pid);
    proc_fixture_pid_ns=NULL;
    lookup_user_base=lookup_user_bytes=0;
    sched_task_pty_release(&actor);
    vfs_path_put(&actor.fs_paths.cwd);vfs_path_put(&actor.fs_paths.root);
    vfs_namespace_put(owned);
    while(vfs_reclaim_pending())vfs_reclaim_mounts(UINT32_MAX);
    assert(owner->references==1);
    assert(!g_volumes[4].vfs_mounts && !storage_inode_volume_busy(4));
    tmpfs_destroy(proc_fixture);g_volumes[4]=(struct storage_volume){0};
    user_namespace_put(owner);user_namespace_put(sibling);
    for(unsigned i=0;i<3;++i)assert(!tmpfs_unlink(fs,directories[i],true));
    puts("PASS scoped filesystems: mapped tmpfs/devpts, backend remount, context transfer, rollback and lifetime");
}

/** @brief Exercise the detached tmpfs lifecycle used by systemd credentials. */
static void runtime_new_mount_api(struct vfs_namespace *ns,const struct vfs_path *root,
                                  struct tmpfs_super *fs)
{
    struct {
        char type[8],other_type[8],inodes[16],size[8],mode[8],noswap[8],ro[4];
        char count[8],bytes[16],permissions[8],target[32],empty[1],dot[2],credential[16];
        char source[8],label[32],later[32],next[32],long_source[257];
    } user={"tmpfs","ramfs","nr_inodes","size","mode","noswap","ro",
            "1024","1048576","0700","/new-mount-api","",".","credential",
            "source","example, source","later, source","next"};
    struct task actor={.pid=906,.fsuid=1000,.fsgid=1000,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!tmpfs_create(fs,user.target,LINUX_S_IFDIR|0755,NULL,NULL));

    assert(scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.other_type,0,0,0,0)==-ENODEV);
    assert(scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,2,0,0,0)==-EINVAL);
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,31,6,0,0,0)==-EBADF);
    actor.cap_effective=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;

    /* A pending syscall retains its context when the descriptor is reused. */
    int context=scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,1,0,0,0);
    assert(context>=0);
    assert(task_descriptor_for_fd(&actor,context)->fd_flags & RELIEFOS_FD_CLOEXEC);
    int duplicate=task_duplicate_file_fd(&actor,context,0,0);
    assert(duplicate>=0);
    struct task_file *pin=task_file_get(task_file_for_fd(&actor,context));
    assert(pin);
    actor.syscall_fd=context;actor.syscall_file=pin;actor.syscall_file_number=__NR_fsconfig;
    task_discard_file_fd(&actor,context);
    int replacement=scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0);
    assert(replacement==context && task_file_for_fd(&actor,replacement)!=pin);
    assert(task_file_for_fd(&actor,duplicate)==pin);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,(uintptr_t)user.inodes,(uintptr_t)user.count,0));
    actor.syscall_file=NULL;task_file_put(pin);
    task_discard_file_fd(&actor,replacement);
    context=duplicate;
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,0,0,0,0)==-EINVAL);
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.source,0,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.label,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.later,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,(uintptr_t)user.size,(uintptr_t)user.bytes,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.noswap,0,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,(uintptr_t)user.mode,(uintptr_t)user.permissions,0));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0)==-EBUSY);
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.later,0)==-EBUSY);
    test_fail_heap_after=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,1,0x0e,0,0)==-ENOMEM);
    test_fail_heap_after=-1;
    sched_task_limits(&actor)->nofile.rlim_cur=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,1,0x0e,0,0)==-EMFILE);
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    /* NOSYMFOLLOW is optional and systemd retries after EINVAL. */
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,1,0x20000e,0,0)==-EINVAL);
    int mountfd=scoped_mount_call(ns,&actor,__NR_fsmount,context,1,0x0e,0,0);
    assert(mountfd>=0);
    struct task_file *mount_file=task_file_for_fd(&actor,mountfd);
    assert(mount_file && vfs_path_node(&mount_file->path_ref));
    assert(!strcmp(mount_file->path_ref.mount->source,user.label));
    assert((vfs_path_mount_flags(&mount_file->path_ref)&(MS_NODEV|MS_NOSUID|MS_NOEXEC))==
           (MS_NODEV|MS_NOSUID|MS_NOEXEC));
    int reopened=syscall_open_object(ns,&actor,mountfd,(uintptr_t)user.dot,LINUX_O_DIRECTORY,0);
    assert(reopened>=0);
    assert(vfs_path_equal(&task_file_for_fd(&actor,reopened)->path_ref,&mount_file->path_ref));
    struct vfs_path file={0};struct reliefos_permissions mode={0600,1000,1000};uint32_t done=0;
    assert(!vfs_path_new_file(&mount_file->path_ref,"credential",&mode,&file));
    assert(!vfs_path_write(&file,0,"secret",6,&done) && done==6);
    task_discard_file_fd(&actor,reopened);
    int writer=syscall_open_object(ns,&actor,mountfd,(uintptr_t)user.credential,LINUX_O_RDWR,0);
    assert(writer>=0);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.later,0));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.ro,0,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,7,0,0,0)==-EBUSY);
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.next,0)==-EINVAL);
    assert(!vfs_path_write(&file,0,"s",1,&done));
    task_discard_file_fd(&actor,writer);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,7,0,0,0));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.next,0));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,7,0,0,0));
    assert(!strcmp(mount_file->path_ref.mount->source,user.label));
    assert(vfs_path_write(&file,0,"x",1,&done)==-EROFS);
    assert(scoped_mount_call(ns,&actor,__NR_move_mount,mountfd,(uintptr_t)user.empty,
        (uint32_t)LINUX_AT_FDCWD,(uintptr_t)user.target,0x204)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_move_mount,mountfd,(uintptr_t)user.empty,
        (uint32_t)LINUX_AT_FDCWD,(uintptr_t)user.target,4));
    struct vfs_path attached={0},found={0};
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&attached));
    assert(vfs_path_equal(&attached,&mount_file->path_ref));
    char table[4096];uint32_t table_count=0;
    assert(!vfs_read_mount_table(ns,root,true,0,table,sizeof(table)-1,&table_count));
    table[table_count]=0;
    assert(strstr(table," - tmpfs example,\\040source "));
    assert(!vfs_path_lookup(ns,root,&attached,"credential",0,&found));
    char text[8];assert(!vfs_path_read(&found,0,text,sizeof(text),&done) && done==6 && !memcmp(text,"secret",6));
    vfs_path_put(&found);vfs_path_put(&file);
    task_discard_file_fd(&actor,context);task_discard_file_fd(&actor,mountfd);
    assert(!vfs_mount_unmount(ns,&attached));vfs_path_put(&attached);
    assert(!tmpfs_unlink(fs,user.target,true));

    context=scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0);
    assert(context>=0);
    memset(user.long_source,'x',256);user.long_source[256]=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.long_source,0)==-EINVAL);
    user.long_source[255]=0;
    test_fail_heap_after=2;
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.long_source,0)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.long_source,0));
    task_discard_file_fd(&actor,context);
    context=scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0);
    assert(context>=0);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.empty,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.later,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0));
    mountfd=scoped_mount_call(ns,&actor,__NR_fsmount,context,0,0,0,0);
    assert(mountfd>=0 && !strcmp(task_file_for_fd(&actor,mountfd)->path_ref.mount->source,""));
    task_discard_file_fd(&actor,context);task_discard_file_fd(&actor,mountfd);
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS new mount API: source, FD reuse, failed publication, readonly retry, reopen and attach");
}

/** @brief Exercise proc context and legacy mount option forwarding. */
static void runtime_proc_mount_api(struct vfs_namespace *ns,const struct vfs_path *root,
                                   struct tmpfs_super *fs)
{
    struct tmpfs_super *proc_fixture=NULL;
    assert(!g_volumes[4].ready);
    assert(!tmpfs_new(4,0,NULL,0,0,&proc_fixture));
    g_volumes[4]=(struct storage_volume){.volume_id=4,.kind=STORAGE_VOLUME_ANONYMOUS,
        .ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,
        .tmpfs=proc_fixture};
    struct {
        char type[8], size[8], bytes[16], hidepid[8], invisible[16], gid[8], group[8];
        char options[40], target[32], empty[1], source[8];
    } user={"proc","size","1048576","hidepid","invisible","gid","77",
            "hidepid=invisible,gid=77","/proc-new-api","","source"};
    struct task actor={.pid=907,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!tmpfs_create(fs,user.target,LINUX_S_IFDIR|0755,NULL,NULL));

    int context=scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,1,0,0,0);
    assert(context>=0);
    assert(task_descriptor_for_fd(&actor,context)->fd_flags & RELIEFOS_FD_CLOEXEC);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.type,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.size,(uintptr_t)user.bytes,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.hidepid,(uintptr_t)user.invisible,0));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.gid,(uintptr_t)user.group,0));
    test_fail_heap_after=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,0,0,0,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0));
    assert(!strcmp(proc_fixture_options,"hidepid=invisible,gid=77"));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0)==-EBUSY);
    int mountfd=scoped_mount_call(ns,&actor,__NR_fsmount,context,1,0x0e,0,0);
    assert(mountfd>=0);
    struct task_file *mount_file=task_file_for_fd(&actor,mountfd);
    assert(mount_file && vfs_path_node(&mount_file->path_ref)->volume_id==4);
    assert(!strcmp(mount_file->path_ref.mount->source,"proc"));
    assert((vfs_path_mount_flags(&mount_file->path_ref)&(MS_NODEV|MS_NOSUID|MS_NOEXEC))==
           (MS_NODEV|MS_NOSUID|MS_NOEXEC));
    assert(!scoped_mount_call(ns,&actor,__NR_move_mount,mountfd,(uintptr_t)user.empty,
        (uint32_t)LINUX_AT_FDCWD,(uintptr_t)user.target,4));
    struct vfs_path attached={0};
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&attached));
    assert(vfs_path_equal(&attached,&mount_file->path_ref));
    task_discard_file_fd(&actor,context);task_discard_file_fd(&actor,mountfd);
    assert(!vfs_mount_unmount(ns,&attached));vfs_path_put(&attached);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,(uintptr_t)user.type,
        (uintptr_t)user.target,(uintptr_t)user.type,0,(uintptr_t)user.options));
    assert(!strcmp(proc_fixture_options,user.options));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&attached));
    assert(!vfs_mount_unmount(ns,&attached));vfs_path_put(&attached);
    assert(!tmpfs_unlink(fs,user.target,true));
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    assert(!g_volumes[4].vfs_mounts && !storage_inode_volume_busy(4));
    tmpfs_destroy(proc_fixture);g_volumes[4]=(struct storage_volume){0};
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS proc mount API: parameter validation, create retry, legacy options and attachment");
}

/** @brief Check captured network-owner authority and failed context publication. */
static void runtime_sysfs_owner_mount_api(struct vfs_namespace *ns,const struct vfs_path *root,
                                          const char *type,const char *target)
{
    struct task creator={.euid=5000};
    struct user_namespace *owner=NULL,*sibling=NULL;
    assert(!user_namespace_create(&creator,&owner));
    assert(!user_namespace_create(&creator,&sibling));
    struct net_namespace *network=NULL;
    assert(!net_namespace_create(owner,&network));
    struct task actor={.pid=909,.user_ns=owner,.euid=5000,
        .cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct vfs_namespace *owned=NULL;
    assert(!vfs_namespace_clone_owned(ns,owner,&actor.fs_paths.root,&actor.fs_paths.cwd,&owned));
    uint64_t references=owner->references;
    assert(scoped_mount_call(owned,&actor,__NR_fsopen,(uintptr_t)type,0,0,0,0)==-EPERM);
    assert(scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,(uintptr_t)type,
        (uintptr_t)target,(uintptr_t)type,0,0)==-EPERM);
    assert(owner->references==references);

    actor.net_ns=network;
    sched_task_limits(&actor)->nofile.rlim_cur=0;
    assert(scoped_mount_call(owned,&actor,__NR_fsopen,(uintptr_t)type,0,0,0,0)==-EMFILE);
    assert(owner->references==references && network->references==1);
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    bool opened=false;
    int context=-1;
    for(int budget=0;budget<16 && !opened;++budget) {
        test_fail_heap_after=budget;
        context=scoped_mount_call(owned,&actor,__NR_fsopen,(uintptr_t)type,0,0,0,0);
        test_fail_heap_after=-1;
        opened=context>=0;
        if(!opened) {
            assert(context==-ENOMEM);
            assert(owner->references==references && network->references==1);
        }
    }
    assert(opened && owner->references==references+1 && network->references==2);
    assert(!(task_descriptor_for_fd(&actor,context)->fd_flags & RELIEFOS_FD_CLOEXEC));
    actor.cap_effective=0;
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    actor.user_ns=sibling;actor.net_ns=NULL;
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0)==-EPERM);
    assert(owner->references==references+1);
    actor.user_ns=owner;
    /* Moving networks cannot replace the owner captured when the context opened. */
    initial_sysfs_error=true;
    assert(scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0)==-EIO);
    initial_sysfs_error=false;
    assert(owner->references==references+1);
    assert(sysfs_fixture_network==network && network->references==2);
    assert(!scoped_mount_call(owned,&actor,__NR_fsconfig,context,6,0,0,0));
    assert(sysfs_fixture_network==network);
    int mountfd=scoped_mount_call(owned,&actor,__NR_fsmount,context,0,0,0,0);
    assert(mountfd>=0);
    struct task_file *mount_file=task_file_for_fd(&actor,mountfd);
    assert(vfs_path_user_namespace(&mount_file->path_ref)==owner);
    assert(!strcmp(mount_file->path_ref.mount->source,"none"));
    assert(!(task_descriptor_for_fd(&actor,mountfd)->fd_flags & RELIEFOS_FD_CLOEXEC));
    task_discard_file_fd(&actor,context);task_discard_file_fd(&actor,mountfd);
    while(vfs_reclaim_pending())vfs_reclaim_mounts(UINT32_MAX);
    assert(owner->references==references);

    actor.net_ns=network;
    assert(!scoped_mount_call(owned,&actor,LINUX_SYS_MOUNT,(uintptr_t)type,
        (uintptr_t)target,(uintptr_t)type,0,0));
    struct vfs_path attached={0};
    assert(!vfs_path_lookup(owned,&actor.fs_paths.root,&actor.fs_paths.cwd,target,0,&attached));
    assert(vfs_path_user_namespace(&attached)==owner);
    assert(!vfs_mount_unmount(owned,&attached));vfs_path_put(&attached);
    actor.net_ns=NULL;
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    vfs_namespace_put(owned);
    while(vfs_reclaim_pending())vfs_reclaim_mounts(UINT32_MAX);
    assert(network->references==1);
    net_namespace_put(network);
    assert(owner->references==1 && sibling->references==1);
    user_namespace_put(owner);user_namespace_put(sibling);
    puts("PASS sysfs network owner admission, captured CREATE authority and reference rollback");
}

/** @brief Exercise sysfs creation and attachment in the initial user namespace. */
static void runtime_sysfs_mount_api(struct vfs_namespace *ns,const struct vfs_path *root,
                                    struct tmpfs_super *fs)
{
    struct tmpfs_super *sysfs_fixture=NULL;
    assert(!g_volumes[5].ready);
    assert(!tmpfs_new(5,0,NULL,0,0,&sysfs_fixture));
    g_volumes[5]=(struct storage_volume){.volume_id=5,.kind=STORAGE_VOLUME_ANONYMOUS,
        .ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,
        .tmpfs=sysfs_fixture};
    struct {
        char type[8],source[8],label[24],unknown[16],value[8],ro[4],rw[4];
        char target[32],empty[1];
    } user={"sysfs","source","sysfs fixture","unknown","1","ro","rw",
            "/sysfs-new-api",""};
    struct task actor={.pid=908,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!tmpfs_create(fs,user.target,LINUX_S_IFDIR|0755,NULL,NULL));

    actor.cap_effective=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,2,0,0,0)==-EINVAL);
    int context=scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,1,0,0,0);
    if(context<0)fprintf(stderr,"sysfs mount API fsopen returned %d, expected a descriptor\n",context);
    assert(context>=0);
    assert(task_descriptor_for_fd(&actor,context)->fd_flags & RELIEFOS_FD_CLOEXEC);
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,0,0,0,0)==-EINVAL);
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.source,0,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.label,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.source,(uintptr_t)user.type,0)==-EINVAL);
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,1,
        (uintptr_t)user.unknown,(uintptr_t)user.value,0)==-EINVAL);
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.unknown,0,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.ro,0,0));
    actor.cap_effective=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0));
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0)==-EBUSY);
    actor.cap_effective=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,1,0x0e,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(scoped_mount_call(ns,&actor,__NR_fsmount,context,2,0,0,0)==-EINVAL);
    int mountfd=scoped_mount_call(ns,&actor,__NR_fsmount,context,1,0x0e,0,0);
    assert(mountfd>=0);
    assert(task_descriptor_for_fd(&actor,mountfd)->fd_flags & RELIEFOS_FD_CLOEXEC);
    struct task_file *mount_file=task_file_for_fd(&actor,mountfd);
    assert(mount_file && vfs_path_node(&mount_file->path_ref)->volume_id==5);
    assert(!strcmp(mount_file->path_ref.mount->source,user.label));
    assert(!vfs_path_user_namespace(&mount_file->path_ref));
    assert((vfs_path_mount_flags(&mount_file->path_ref)&(MS_RDONLY|MS_NODEV|MS_NOSUID|MS_NOEXEC))==
           (MS_RDONLY|MS_NODEV|MS_NOSUID|MS_NOEXEC));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.rw,0,0));
    actor.cap_effective=0;
    assert(scoped_mount_call(ns,&actor,__NR_fsconfig,context,7,0,0,0)==-EPERM);
    assert(vfs_path_mount_flags(&mount_file->path_ref)&MS_RDONLY);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,7,0,0,0));
    assert(!(vfs_path_mount_flags(&mount_file->path_ref)&MS_RDONLY));
    assert(!strcmp(mount_file->path_ref.mount->source,user.label));
    actor.cap_effective=0;
    assert(scoped_mount_call(ns,&actor,__NR_move_mount,mountfd,(uintptr_t)user.empty,
        (uint32_t)LINUX_AT_FDCWD,(uintptr_t)user.target,4)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(!scoped_mount_call(ns,&actor,__NR_move_mount,mountfd,(uintptr_t)user.empty,
        (uint32_t)LINUX_AT_FDCWD,(uintptr_t)user.target,4));
    struct vfs_path attached={0};
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&attached));
    assert(vfs_path_equal(&attached,&mount_file->path_ref));
    task_discard_file_fd(&actor,context);task_discard_file_fd(&actor,mountfd);
    assert(!vfs_mount_unmount(ns,&attached));vfs_path_put(&attached);
    /* Explicit attachment readonly survives a shared backend rw transition. */
    context=scoped_mount_call(ns,&actor,__NR_fsopen,(uintptr_t)user.type,0,0,0,0);
    assert(context>=0);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.ro,0,0));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,6,0,0,0));
    mountfd=scoped_mount_call(ns,&actor,__NR_fsmount,context,0,MS_RDONLY,0,0);
    assert(mountfd>=0);
    mount_file=task_file_for_fd(&actor,mountfd);
    assert(vfs_path_mount_flags(&mount_file->path_ref)&MS_RDONLY);
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,0,(uintptr_t)user.rw,0,0));
    assert(!scoped_mount_call(ns,&actor,__NR_fsconfig,context,7,0,0,0));
    assert(vfs_path_mount_flags(&mount_file->path_ref)&MS_RDONLY);
    task_discard_file_fd(&actor,context);task_discard_file_fd(&actor,mountfd);
    runtime_sysfs_owner_mount_api(ns,root,user.type,user.target);
    assert(!tmpfs_unlink(fs,user.target,true));
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    assert(!g_volumes[5].vfs_mounts && !storage_inode_volume_busy(5));
    tmpfs_destroy(sysfs_fixture);g_volumes[5]=(struct storage_volume){0};
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS sysfs mount API source, options, CLOEXEC, authority and attachment");
}

/** @brief Read a generated cgroup control by its retained inode and check exact bytes. */
static void cgroup_check_text(const struct vfs_path *directory,const char *name,const char *expected)
{
    struct vfs_path file={0};char data[80];uint32_t count=0;
    assert(!vfs_path_lookup_child(directory,name,&file));
    assert(!vfs_path_read(&file,0,data,sizeof(data),&count));
    if(count!=strlen(expected) || memcmp(data,expected,count))
        fprintf(stderr,"cgroup control %s mismatch, expected %zu bytes '%s', got %u bytes '%.*s'\n",
                name,strlen(expected),expected,count,(int)count,data);
    assert(count==strlen(expected) && !memcmp(data,expected,count));
    vfs_path_put(&file);
}

/** @brief Write one command through a real VFS control and check completion semantics. */
static void cgroup_write_text(const struct vfs_path *directory,const char *name,const char *text,int status)
{
    struct vfs_path file={0};uint32_t count=UINT32_MAX;
    assert(!vfs_path_lookup_child(directory,name,&file));
    assert(vfs_path_write(&file,0,text,strlen(text),&count)==status);
    assert(count==(status ? 0 : strlen(text)));
    vfs_path_put(&file);
}

/** @brief Verify one nameless inode notification from the real inotify core. */
static void cgroup_expect_event(struct fsnotify_instance *instance,int wd,uint32_t mask)
{
    const struct inotify_event *event=NULL;
    assert(fsnotify_peek(instance,&event)==sizeof(*event));
    assert(event->wd==wd && event->mask==mask && !event->cookie && !event->len);
    fsnotify_pop(instance);
}

/** @brief Change a delegated directory and its controls through normal DAC. */
static void cgroup_control_metadata(struct task *actor,const struct vfs_path *group,
                                    const struct vfs_path *alias)
{
    uint64_t saved_caps=actor->cap_effective;
    struct task delegate={.kind=TASK_KIND_USER,.fsuid=1500,.fsgid=1500};
    struct task outsider={.kind=TASK_KIND_USER,.fsuid=1501,.fsgid=1501};
    struct vfs_path procs={0},procs_ro={0},events={0},subtree={0},pids={0};
    struct linux_stat_abi stat;
    assert(!vfs_path_lookup_child(group,"cgroup.procs",&procs));
    assert(!vfs_path_lookup_child(alias,"cgroup.procs",&procs_ro));
    assert(!vfs_path_lookup_child(group,"cgroup.events",&events));
    assert(!vfs_path_lookup_child(group,"cgroup.subtree_control",&subtree));
    assert(!vfs_path_lookup_child(group,"pids.max",&pids));

    actor->cap_effective|=(1ULL<<CAP_CHOWN)|(1ULL<<CAP_FOWNER);
    assert(!fs_permissions_chown_path(actor,group,1500,1500));
    assert(!vfs_path_stat(&pids,&stat) && stat.st_uid==0 && stat.st_gid==0);
    assert(!vfs_path_stat(&procs,&stat) && stat.st_uid==0 && stat.st_gid==0);
    assert(!fs_permissions_chown_path(actor,&procs,1500,1500));
    assert(!fs_permissions_chown_path(actor,&events,1500,1500));
    assert(!fs_permissions_chown_path(actor,&subtree,1500,1500));
    assert(!vfs_path_stat(&procs_ro,&stat) && stat.st_uid==1500 && stat.st_gid==1500);
    assert(!vfs_path_stat(&events,&stat) && stat.st_mode==(LINUX_S_IFREG|0444));
    assert(!vfs_path_stat(&pids,&stat) && stat.st_uid==0 && stat.st_gid==0);
    assert(!fs_permissions_check_path(&delegate,&procs,FS_ACCESS_WRITE,false));
    assert(fs_permissions_check_path(&delegate,&pids,FS_ACCESS_WRITE,false)==-EACCES);
    assert(fs_permissions_chmod_path(&outsider,&procs,0666)==-EPERM);
    assert(fs_permissions_chmod_path(&delegate,&procs_ro,0666)==-EROFS);
    assert(fs_permissions_chown_path(&delegate,&procs,1501,UINT32_MAX)==-EPERM);
    assert(!fs_permissions_chmod_path(&delegate,&procs,0000));
    assert(!vfs_path_stat(&procs_ro,&stat) && stat.st_mode==LINUX_S_IFREG);
    assert(!vfs_path_stat(&subtree,&stat) && stat.st_mode==(LINUX_S_IFREG|0644));
    assert(!fs_permissions_chown_path(actor,&pids,1500,1500));
    assert(!vfs_path_stat(&pids,&stat) && stat.st_uid==1500 && stat.st_gid==1500);
    actor->cap_effective=saved_caps;

    vfs_path_put(&pids);vfs_path_put(&subtree);vfs_path_put(&events);
    vfs_path_put(&procs_ro);vfs_path_put(&procs);
    puts("PASS cgroup control metadata: exact inode ownership and mode, readonly and DAC");
}

/** @brief Write a user command through the original opened description and real staged I/O. */
static void cgroup_fd_command(struct task *actor,int fd,char *buffer,const char *command,int status)
{
    extern uint64_t mount_backend_write_page;
    struct task_file *file=task_file_for_fd(actor,fd);
    assert(file && file_can_write(file));
    strcpy(buffer,command);
    mount_backend_write_page=(uintptr_t)buffer & ~4095ULL;
    int64_t rc=syscall_regular_io(actor,file,(uintptr_t)buffer,strlen(buffer),0,true,false);
    mount_backend_write_page=0;
    if(rc!=(status ? status : (int64_t)strlen(buffer)))
        fprintf(stderr,"cgroup fd command '%s' returned %lld, expected %d\n",
                command,(long long)rc,status ? status : (int)strlen(buffer));
    assert(rc==(status ? status : (int64_t)strlen(buffer)));
}

/** @brief Verify ownership-based delegation, including OFD credential lifetime and containment. */
static void cgroup_delegation(struct vfs_namespace *ns,struct task *actor,
                              const struct vfs_path *rw,const struct vfs_path *ro)
{
    const uint64_t admin=actor->cap_effective|(1ULL<<CAP_CHOWN);
    const struct reliefos_permissions root_mode={0755,0,0};
    struct vfs_path owned={0},peer={0},owned_ro={0},scope={0},procs={0},control={0};
    assert(!vfs_path_create_node(rw,"managed",LINUX_S_IFDIR,&root_mode,NULL,&owned));
    assert(!vfs_path_create_node(rw,"peer",LINUX_S_IFDIR,&root_mode,NULL,&peer));
    assert(!vfs_path_lookup_child(ro,"managed",&owned_ro));
    actor->cap_effective=admin;
    assert(!fs_permissions_chown_path(actor,&owned,1500,1500));
    assert(!fs_permissions_chown_path(actor,&peer,1500,1500));
    assert(!vfs_path_lookup_child(&peer,"cgroup.procs",&control));
    assert(!fs_permissions_chown_path(actor,&control,1500,1500));vfs_path_put(&control);
    assert(!vfs_path_lookup_child(&owned,"cgroup.procs",&procs));
    assert(!fs_permissions_chown_path(actor,&procs,0,5010));
    assert(!fs_permissions_chmod_path(actor,&procs,0664));
    assert(!vfs_path_lookup_child(&owned,"cgroup.subtree_control",&control));
    assert(!fs_permissions_chown_path(actor,&control,1500,1500));vfs_path_put(&control);
    assert(!vfs_path_lookup_child(&owned,"pids.max",&control));
    assert(!fs_permissions_chown_path(actor,&control,1500,1500));vfs_path_put(&control);

    _Alignas(4096) struct {
        char command[16], child[40], outside[40], on_ro[40];
        char child_procs[64], parent_procs[64], peer_procs[64], ro_procs[64];
        char subtree[64], pids_max[64], peer_max[64], ro_max[64], threads[64];
    } user={.child="/cgroup/managed/init.scope",.outside="/cgroup/forbidden",
        .on_ro="/cgroup-ro/managed/forbidden",.child_procs="/cgroup/managed/init.scope/cgroup.procs",
        .parent_procs="/cgroup/managed/cgroup.procs",.peer_procs="/cgroup/peer/cgroup.procs",
        .ro_procs="/cgroup-ro/managed/cgroup.procs",.subtree="/cgroup/managed/cgroup.subtree_control",
        .pids_max="/cgroup/managed/pids.max",.peer_max="/cgroup/peer/pids.max",
        .ro_max="/cgroup-ro/managed/pids.max",.threads="/cgroup/managed/init.scope/cgroup.threads"};
    uintptr_t saved_base=lookup_user_base;size_t saved_bytes=lookup_user_bytes;
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    actor->fsuid=actor->fsgid=1500;actor->cap_effective=0;
    assert(!syscall_create_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.child,LINUX_S_IFDIR,0755,NULL));
    assert(syscall_create_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.outside,LINUX_S_IFDIR,0755,NULL)==-EACCES);
    assert(syscall_create_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.on_ro,LINUX_S_IFDIR,0755,NULL)==-EROFS);
    assert(vfs_path_create_node(rw,"forbidden",LINUX_S_IFDIR,&root_mode,NULL,NULL)==-EACCES);
    assert(vfs_path_remove(ns,&peer,true)==-EACCES);
    assert(!vfs_path_lookup_child(&owned,"init.scope",&scope));
    struct linux_stat_abi attributes;
    assert(!vfs_path_stat(&scope,&attributes) && attributes.st_uid==1500 && attributes.st_gid==1500);

    const uint32_t delegated_gid=5010;
    assert(!task_groups_set(actor,&delegated_gid,1));
    int fd=syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.child_procs,LINUX_O_WRONLY|LINUX_O_TRUNC,0);
    assert(fd>=0);
    int moved_fd=task_duplicate_file_fd(actor,fd,0,0);assert(moved_fd>=0);
    task_discard_file_fd(actor,fd);
    cgroup_fd_command(actor,moved_fd,user.command,"0",-EACCES);
    assert(!actor->cgroup && !cgroup_tasks[1]->cgroup);

    /* A later writer's raised credentials must not widen the existing OFD. */
    actor->fsuid=actor->fsgid=0;actor->cap_effective=admin;
    cgroup_fd_command(actor,moved_fd,user.command,"0",-EACCES);
    cgroup_write_text(&owned,"cgroup.procs","0",0);
    actor->fsuid=actor->fsgid=1500;actor->cap_effective=0;

    /* The original supplementary group authorizes the common ancestor,
     * even after the opener replaces its live group list. */
    assert(!task_groups_set(actor,NULL,0));
    assert(syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.parent_procs,LINUX_O_WRONLY,0)==-EACCES);
    cgroup_fd_command(actor,moved_fd,user.command,"904\n",0);
    cgroup_check_text(&scope,"cgroup.procs","903\n");
    cgroup_check_text(&scope,"cgroup.threads","903\n904\n");
    assert(!task_groups_set(actor,&delegated_gid,1));
    assert(syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.ro_procs,LINUX_O_WRONLY,0)==-EROFS);
    fd=syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.peer_procs,LINUX_O_WRONLY,0);assert(fd>=0);
    cgroup_fd_command(actor,fd,user.command,"0",-EACCES);task_discard_file_fd(actor,fd);
    cgroup_check_text(&scope,"cgroup.procs","903\n");
    cgroup_check_text(&peer,"cgroup.procs","");

    fd=syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.subtree,LINUX_O_WRONLY|LINUX_O_TRUNC,0);assert(fd>=0);
    cgroup_fd_command(actor,fd,user.command,"+pids",0);task_discard_file_fd(actor,fd);
    cgroup_check_text(&scope,"pids.current","2\n");
    assert(syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.peer_max,LINUX_O_WRONLY,0)==-EACCES);
    assert(syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.ro_max,LINUX_O_WRONLY,0)==-EROFS);
    fd=syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.pids_max,LINUX_O_WRONLY,0);assert(fd>=0);
    cgroup_fd_command(actor,fd,user.command,"0",0);
    cgroup_check_text(&owned,"pids.max","0\n");
    cgroup_fd_command(actor,fd,user.command,"invalid",-EINVAL);
    cgroup_check_text(&owned,"pids.max","0\n");
    assert(!vfs_path_lookup_child(&owned,"pids.max",&control));
    assert(!fs_permissions_chmod_path(actor,&control,0444));
    actor->fsuid=actor->fsgid=1501;
    assert(syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.pids_max,LINUX_O_WRONLY,0)==-EACCES);
    cgroup_write_text(&owned,"pids.max","max",-EACCES);
    cgroup_fd_command(actor,fd,user.command,"max",0);task_discard_file_fd(actor,fd);
    cgroup_check_text(&owned,"pids.max","max\n");
    actor->fsuid=actor->fsgid=1500;
    assert(!fs_permissions_chmod_path(actor,&control,0644));vfs_path_put(&control);
    assert(!vfs_path_lookup_child(&scope,"cgroup.threads",&control));
    assert(!fs_permissions_chmod_path(actor,&control,0644));vfs_path_put(&control);
    fd=syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.threads,LINUX_O_WRONLY,0);assert(fd>=0);
    cgroup_fd_command(actor,fd,user.command,"0",-EPERM);task_discard_file_fd(actor,fd);

    fd=syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.parent_procs,LINUX_O_WRONLY,0);assert(fd>=0);
    actor->fsuid=0;assert(!fs_permissions_chmod_path(actor,&procs,0644));actor->fsuid=1500;
    cgroup_fd_command(actor,fd,user.command,"0",-EACCES);
    actor->fsuid=0;assert(!fs_permissions_chmod_path(actor,&procs,0664));actor->fsuid=1500;
    cgroup_fd_command(actor,fd,user.command,"0",-EBUSY);
    cgroup_write_text(&owned,"cgroup.subtree_control","+memory",0);
    cgroup_write_text(&owned,"cgroup.subtree_control","-pids",0);
    cgroup_fd_command(actor,fd,user.command,"0",-EBUSY);
    cgroup_write_text(&owned,"cgroup.subtree_control","-memory",0);
    cgroup_fd_command(actor,fd,user.command,"0",0);
    cgroup_write_text(&owned,"cgroup.subtree_control","+memory",-EBUSY);
    cgroup_write_text(&owned,"cgroup.subtree_control","+pids",0);
    cgroup_check_text(&owned,"cgroup.type","domain threaded\n");
    cgroup_check_text(&scope,"cgroup.type","domain invalid\n");
    cgroup_write_text(&owned,"cgroup.subtree_control","+memory",-EOPNOTSUPP);
    cgroup_fd_command(actor,moved_fd,user.command,"0",-EOPNOTSUPP);
    cgroup_fd_command(actor,fd,user.command,"0",0);task_discard_file_fd(actor,fd);
    assert(vfs_path_remove(ns,&owned_ro,true)==-EROFS);
    assert(!syscall_remove_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.child,true));
    cgroup_fd_command(actor,moved_fd,user.command,"0",-ENODEV);
    task_discard_file_fd(actor,moved_fd);
    task_groups_release(actor);

    actor->fsuid=actor->fsgid=0;actor->cap_effective=admin;
    cgroup_write_text(rw,"cgroup.procs","0",0);
    assert(!vfs_path_remove(ns,&owned,true) && !vfs_path_remove(ns,&peer,true));
    vfs_path_put(&procs);vfs_path_put(&scope);vfs_path_put(&owned_ro);
    vfs_path_put(&peer);vfs_path_put(&owned);
    lookup_user_base=saved_base;lookup_user_bytes=saved_bytes;
    puts("PASS cgroup2 delegation: writable child, opener DAC, containment, readonly and protected controls");
}

/** @brief Exercise cgroup attachments, generated controls, migration and inode lifetime. */
static void cgroup_mount_syscalls(struct vfs_namespace *ns,const struct vfs_path *root)
{
    assert(!vfs_kernel_mkdir(ns,"/cgroup",0755));
    assert(!vfs_kernel_mkdir(ns,"/cgroup-ro",0755));
    const uint64_t admin=(1ULL<<CAP_SYS_ADMIN)|(1ULL<<CAP_DAC_OVERRIDE);
    struct task actor={.pid=903,.kind=TASK_KIND_USER,.state=TASK_RUNNING,.cap_effective=admin};
    struct task thread={.pid=904,.tgid=903,.kind=TASK_KIND_USER,.state=TASK_READY};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    cgroup_tasks[0]=&actor;cgroup_tasks[1]=&thread;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct {char source[16],target[32],type[16],options[40];} user={
        "cgroup2","/cgroup","cgroup2","nsdelegate,memory_recursiveprot"};
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,(uintptr_t)user.source,
        (uintptr_t)user.target,(uintptr_t)user.type,MS_NODEV|MS_NOSUID,(uintptr_t)user.options));
    strcpy(user.target,"/cgroup-ro");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,(uintptr_t)user.source,
        (uintptr_t)user.target,(uintptr_t)user.type,MS_NOSUID|MS_RDONLY,(uintptr_t)user.options));
    struct vfs_path rw={0},ro={0},group={0},alias={0},old={0},fresh={0},events={0};
    assert(!vfs_path_lookup(ns,root,root,"/cgroup",0,&rw));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&ro));
    struct linux_statfs_abi fs;
    assert(!vfs_path_statfs(&ro,&fs) && fs.f_type==0x63677270 && (fs.f_flags&LINUX_ST_RDONLY));
    assert(!vfs_path_statfs(&rw,&fs) && fs.f_type==0x63677270 && !(fs.f_flags&LINUX_ST_RDONLY));
    cgroup_check_text(&rw,"cgroup.controllers","cpu memory pids\n");
    cgroup_check_text(&rw,"cgroup.subtree_control","");
    struct reliefos_permissions mode={.mode=0755};
    assert(vfs_path_create_node(&ro,"jobs",LINUX_S_IFDIR,&mode,NULL,&group)==-EROFS);
    test_fail_heap_after=2;
    assert(vfs_path_create_node(&rw,"jobs",LINUX_S_IFDIR,&mode,NULL,&group)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(vfs_path_lookup_child(&ro,"jobs",&group)==-ENOENT);
    assert(!vfs_path_create_node(&rw,"jobs",LINUX_S_IFDIR,&mode,NULL,&group));
    assert(!vfs_path_lookup_child(&ro,"jobs",&alias));
    struct linux_stat_abi a,b;
    assert(!vfs_path_stat(&group,&a) && !vfs_path_stat(&alias,&b));
    assert(a.st_dev==b.st_dev && a.st_ino==b.st_ino);
    cgroup_check_text(&alias,"cgroup.controllers","");
    assert(vfs_path_lookup_child(&alias,"pids.max",&fresh)==-ENOENT);
    cgroup_write_text(&ro,"cgroup.subtree_control","+pids",-EROFS);
    cgroup_write_text(&rw,"cgroup.subtree_control","+pids +nope",-EINVAL);
    cgroup_check_text(&rw,"cgroup.subtree_control","");
    cgroup_write_text(&rw,"cgroup.subtree_control","+pids\n",0);
    assert(!vfs_path_lookup_child(&alias,"pids.max",&old));
    assert(!vfs_path_lookup_child(&alias,"cgroup.events",&events));
    cgroup_control_metadata(&actor,&group,&alias);
    cgroup_write_text(&rw,"cgroup.subtree_control","+memory",0);
    cgroup_delegation(ns,&actor,&rw,&ro);
    cgroup_write_text(&rw,"cgroup.subtree_control","-memory",0);
    struct fsnotify_instance *watch=NULL;
    struct fsnotify_key key;
    assert(!fsnotify_create(0,NULL,NULL,&watch));
    assert(!vfs_notify_key(&events,&key));
    int population=fsnotify_add_watch(watch,&key,IN_MODIFY);assert(population>0);
    assert(!vfs_notify_key(&old,&key));
    int removed=fsnotify_add_watch(watch,&key,IN_DELETE_SELF);assert(removed>0);

    cgroup_write_text(&group,"pids.max","0",0);
    actor.cap_effective=0;
    cgroup_write_text(&group,"cgroup.procs","904",-EACCES);
    actor.cap_effective=admin;
    cgroup_write_text(&group,"cgroup.procs","904\n",0);
    cgroup_check_text(&alias,"cgroup.procs","903\n");
    cgroup_check_text(&alias,"cgroup.threads","903\n904\n");
    cgroup_check_text(&alias,"pids.current","2\n");
    cgroup_check_text(&alias,"pids.peak","2\n");
    cgroup_check_text(&alias,"cgroup.events","populated 1\nfrozen 0\n");
    char membership[32]={0};
    struct text_stream output={.offset=3,.buffer=membership,.capacity=sizeof(membership)-1};
    cgroup2_proc_emit(&thread,&output);assert(!strcmp(membership,"/jobs\n"));
    assert(!fsnotify_ready(watch));cgroup2_service(16);
    cgroup_expect_event(watch,population,IN_MODIFY);
    assert(vfs_path_remove(ns,&group,true)==-EBUSY);
    cgroup_write_text(&rw,"cgroup.procs","0",0);
    cgroup2_service(16);cgroup_expect_event(watch,population,IN_MODIFY);
    cgroup_check_text(&group,"pids.current","0\n");

    cgroup_write_text(&rw,"cgroup.subtree_control","-pids",0);
    cgroup_expect_event(watch,removed,IN_DELETE_SELF);
    cgroup_expect_event(watch,removed,IN_IGNORED);
    cgroup_write_text(&rw,"cgroup.subtree_control","+pids",0);
    cgroup_check_text(&alias,"pids.max","max\n");
    assert(!vfs_path_lookup_child(&alias,"pids.max",&fresh));
    assert(!vfs_path_stat(&old,&a) && !a.st_nlink && !vfs_path_stat(&fresh,&b) && a.st_ino!=b.st_ino);
    assert(b.st_uid==0 && b.st_gid==0 && b.st_mode==(LINUX_S_IFREG|0644));
    char byte;uint32_t count=0;
    assert(vfs_path_read(&old,0,&byte,1,&count)==-ENODEV && !count);
    assert(vfs_path_write(&old,0,"0",1,&count)==-EROFS && !count);
    assert(vfs_path_remove(ns,&alias,true)==-EROFS);
    assert(!vfs_path_remove(ns,&group,true));
    assert(!vfs_path_stat(&events,&a) && !a.st_nlink);
    assert(vfs_path_read(&events,0,&byte,1,&count)==-ENODEV && !count);
    struct vfs_path recreated={0};
    assert(!vfs_path_create_node(&rw,"jobs",LINUX_S_IFDIR,&mode,NULL,&recreated));
    assert(!vfs_path_stat(&group,&a) && !a.st_nlink);
    assert(!vfs_path_stat(&recreated,&b) && b.st_nlink==2 && a.st_ino!=b.st_ino);
    assert(!vfs_path_remove(ns,&recreated,true));vfs_path_put(&recreated);
    vfs_path_put(&fresh);vfs_path_put(&old);vfs_path_put(&events);
    vfs_path_put(&alias);vfs_path_put(&group);
    cgroup_write_text(&rw,"cgroup.subtree_control","-pids",0);
    fsnotify_put(watch);cgroup2_service(16);
    assert(!vfs_mount_unmount(ns,&ro));vfs_path_put(&ro);
    assert(!vfs_mount_unmount(ns,&rw));vfs_path_put(&rw);
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    cgroup_tasks[0]=cgroup_tasks[1]=NULL;
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS cgroup2 mount syscall: shared hierarchy, readonly, TID migration, notifications and retired inode keys");
}
/** @brief Exercise publication, allocation retry and userspace inode ownership.
 * @param ns Live fixture namespace. @param root Its retained root path.
 * DRM availability models the provider's real inventory transitions.
 */
static void devtmpfs_device_lifecycle(struct vfs_namespace *ns,const struct vfs_path *root)
{
    bool saved_registered=test_drm_registered,saved_render=test_drm_render_ready;
    struct vfs_path directory={0},node={0};
    test_drm_registered=true;
    test_drm_render_ready=true;
    devtmpfs_notify();
    assert(devtmpfs_pending() && !devtmpfs_refresh() && !devtmpfs_pending());
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/dri",0,&directory));
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/dri/renderD128",0,&node));
    struct linux_stat_abi status;
    assert(!vfs_path_stat(&node,&status));
    assert(status.st_mode==(LINUX_S_IFCHR|0600) && status.st_rdev==0xe280);
    struct reliefos_permissions mode={0660,1000,44};
    assert(!vfs_path_permissions(&node,&mode,true));
    uint64_t inode=status.st_ino;
    vfs_path_put(&node);
    devtmpfs_notify();
    assert(!devtmpfs_refresh());
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/dri/renderD128",0,&node));
    assert(!vfs_path_stat(&node,&status) && status.st_ino==inode);
    assert(!vfs_path_permissions(&node,&mode,false) && mode.mode==0660 && mode.uid==1000 && mode.gid==44);
    vfs_path_put(&node);

    test_drm_render_ready=false;
    devtmpfs_notify();
    test_fail_heap_after=0;
    assert(devtmpfs_refresh()==-ENOMEM && devtmpfs_pending());
    test_fail_heap_after=-1;
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/dri/renderD128",0,&node));
    vfs_path_put(&node);
    assert(!devtmpfs_refresh() && !devtmpfs_pending());
    assert(vfs_path_lookup(ns,root,root,"/devtmp-one/dri/renderD128",0,&node)==-ENOENT);

    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/dri/card0",0,&node));
    assert(!vfs_path_remove(ns,&node,false));
    vfs_path_put(&node);
    devtmpfs_notify();
    assert(!devtmpfs_refresh());
    assert(vfs_path_lookup(ns,root,root,"/devtmp-one/dri/card0",0,&node)==-ENOENT);
    mode=(struct reliefos_permissions){0640,1000,1000};
    assert(!vfs_path_new_file(&directory,"card0",&mode,&node));
    assert(!vfs_path_stat(&node,&status));
    inode=status.st_ino;
    vfs_path_put(&node);
    test_drm_registered=false;
    devtmpfs_notify();
    assert(!devtmpfs_refresh());
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/dri/card0",0,&node));
    assert(!vfs_path_stat(&node,&status) && status.st_ino==inode && (status.st_mode&LINUX_S_IFMT)==LINUX_S_IFREG);
    assert(!vfs_path_remove(ns,&node,false));
    vfs_path_put(&node);
    assert(!vfs_path_remove(ns,&directory,true));
    vfs_path_put(&directory);
    test_drm_registered=saved_registered;
    test_drm_render_ready=saved_render;
    devtmpfs_notify();
    assert(!devtmpfs_refresh());
    puts("PASS devtmpfs lifecycle: hotplug, stable metadata, snapshot OOM retry, user deletion and replacement");
}
#define REREAD_FIXTURE_SECTORS 128u

/** @brief Read registered memory-disk sectors without using the host's devices.
 * @param media Borrowed fixed-size disk image. @param first First sector.
 * @param count Number of sectors. @param out Writable sector buffer.
 * @return Zero after a bounded copy.
 */
static int reread_fixture_read(void *media,uint64_t first,uint32_t count,void *out)
{
    assert(first+count<=REREAD_FIXTURE_SECTORS);
    memcpy(out,(uint8_t *)media+first*512,count*512);
    return 0;
}

/** @brief Write registered memory-disk sectors through the raw block path.
 * @param media Borrowed fixed-size disk image. @param first First sector.
 * @param count Number of sectors. @param in Readable sector data.
 * @return Zero after a bounded copy.
 */
static int reread_fixture_write(void *media,uint64_t first,uint32_t count,const void *in)
{
    assert(first+count<=REREAD_FIXTURE_SECTORS);
    memcpy((uint8_t *)media+first*512,in,count*512);
    return 0;
}

/** @brief Publish a new GPT partition on an existing devtmpfs after a reread.
 * @param devices Existing mounted devtmpfs root, not a fresh snapshot.
 */
static void devtmpfs_block_reread(const struct vfs_path *devices)
{
    static const struct block_device_operations ops={.read=reread_fixture_read,.write=reread_fixture_write};
    uint8_t *media=calloc(REREAD_FIXTURE_SECTORS,512);assert(media);
    struct block_device_registration device={.info={
        .device=block_device_allocate_number(false),.blocks=REREAD_FIXTURE_SECTORS,
        .block_size=512,.max_blocks=32,.flags=BLOCK_DEVICE_WRITE_THROUGH,
        .transport=BLOCK_TRANSPORT_USB},.operations=&ops,.context=media};
    assert(!register_block_device(&device));
    uint32_t disk=readonly_disk_slot(device.info.device),done;
    char name[64];
    assert(!storage_disk_device_name(disk,0,name,sizeof(name)));
    assert(!devtmpfs_refresh() && !devtmpfs_pending());
    struct vfs_path node={0};
    assert(vfs_path_lookup_child(devices,name+5,&node)==-ENOENT);

    /* Userspace writes a GPT to the raw disk, not via the native GPT editor. */
    uint8_t gpt[2][512]={0};
    const struct gpt_entry entry={.type_guid={1},.unique_guid={2},.first_lba=34,.last_lba=63};
    struct gpt_header header={.signature=0x5452415020494645ULL,.revision=0x00010000,
        .header_size=sizeof(header),.current_lba=1,.backup_lba=127,
        .first_usable_lba=34,.last_usable_lba=94,.disk_guid={3},
        .partition_entries_lba=2,.partition_entry_count=1,.partition_entry_size=sizeof(entry),
        .partition_entries_crc32=storage_crc32(&entry,sizeof(entry))};
    header.header_crc32=storage_crc32(&header,sizeof(header));
    memcpy(gpt[0],&header,sizeof(header));
    memcpy(gpt[1],&entry,sizeof(entry));
    assert(!storage_disk_block_write(disk,-1,512,gpt,sizeof(gpt),&done) && done==sizeof(gpt));
    assert(!storage_disk_block_reread(disk));
    assert(!devtmpfs_pending());
    assert(!vfs_path_lookup_child(devices,name+5,&node));
    struct linux_stat_abi stat;
    assert(!vfs_path_stat(&node,&stat) && stat.st_mode==(LINUX_S_IFBLK|0600));
    assert(stat.st_rdev==storage_block_rdev(STORAGE_BLOCK_VOLUME_ID(disk,0)));
    vfs_path_put(&node);

    /* A second reread must retire the stale node even while the disk remains. */
    memset(gpt,0,sizeof(gpt));
    assert(!storage_disk_block_write(disk,-1,512,gpt,sizeof(gpt),&done) && done==sizeof(gpt));
    assert(!storage_disk_block_reread(disk) && !devtmpfs_pending());
    assert(vfs_path_lookup_child(devices,name+5,&node)==-ENOENT);
    assert(!unregister_block_device(&device) && !devtmpfs_refresh());
    free(media);
    puts("PASS GPT reread: existing devtmpfs publishes and retires raw-written partition nodes");
}

/** @brief Publish the whole mapper device for an image with a valid MBR.
 * @param devices Existing mounted devtmpfs root.
 */
static void devtmpfs_mapper_hybrid_image(const struct vfs_path *devices)
{
    static uint8_t media[REREAD_FIXTURE_SECTORS * 512] = {
        [450] = 0xcd, [454] = 64, [458] = 32, /* ISO9660 partition. */
        [466] = 0xef, [470] = 96, [474] = 32, /* EFI system partition. */
        [510] = 0x55, [511] = 0xaa,
    };
    static const struct block_device_operations ops = {.read = reread_fixture_read};
    struct block_device_registration device = {.info = {
        .device = block_device_make_number(BLOCK_MAP_MAJOR, 0),
        .blocks = REREAD_FIXTURE_SECTORS, .block_size = 512, .max_blocks = 32,
        .transport = BLOCK_TRANSPORT_MAPPER, .flags = BLOCK_DEVICE_READ_ONLY,
    }, .operations = &ops, .context = media};
    assert(!register_block_device(&device));
    assert(!devtmpfs_refresh() && !devtmpfs_pending());

    struct vfs_path node = {0};
    struct linux_stat_abi stat;
    assert(!vfs_path_lookup_child(devices, "dm-0", &node));
    assert(!vfs_path_stat(&node, &stat) && stat.st_mode == (LINUX_S_IFBLK | 0600));
    assert(stat.st_rdev == device.info.device);
    vfs_path_put(&node);

    uint32_t disk = readonly_disk_slot(device.info.device);
    uint64_t first, sectors;
    assert(!storage_disk_block_info(disk, -1, &first, &sectors));
    assert(first == 0 && sectors == REREAD_FIXTURE_SECTORS);
    assert(storage_disk_block_info(disk, 0, &first, &sectors) == -ENOENT);
    assert(!unregister_block_device(&device) && !devtmpfs_refresh());
    puts("PASS devtmpfs mapper: hybrid image publishes only the whole device");
}

/* udev needs real writable inodes, shared across independent devtmpfs mounts. */
static void devtmpfs_mount_syscalls(struct vfs_namespace *ns,const struct vfs_path *root,struct tmpfs_super *fs)
{
    assert(!tmpfs_create(fs,"/devtmp-one",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/devtmp-two",LINUX_S_IFDIR|0755,NULL,NULL));
    struct task actor={.pid=902,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct {char source[16],target[32],type[16],options[32];} user={
        "udev","/devtmp-one","devtmpfs","mode=0755"};
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,(uintptr_t)user.source,
        (uintptr_t)user.target,(uintptr_t)user.type,MS_NOSUID,(uintptr_t)user.options));
    struct vfs_path one={0},two={0},node={0},alias={0};
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&one));
    strcpy(user.target,"/devtmp-two");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,(uintptr_t)user.source,
        (uintptr_t)user.target,(uintptr_t)user.type,MS_NOEXEC,0));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&two));
    assert(vfs_path_context(&one)==vfs_path_context(&two));
    assert(vfs_path_mount_flags(&one)&MS_NOSUID);
    assert(vfs_path_mount_flags(&two)&MS_NOEXEC);
    assert(!strcmp(one.mount->filesystem,"devtmpfs"));
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/null",0,&node));
    struct linux_stat_abi status;
    assert(!vfs_path_stat(&node,&status));
    assert((status.st_mode&LINUX_S_IFMT)==LINUX_S_IFCHR && status.st_rdev==0x103);
    struct reliefos_permissions mode={0660,123,456};
    assert(!vfs_path_permissions(&node,&mode,true));
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-two/null",0,&alias));
    mode=(struct reliefos_permissions){0};
    assert(!vfs_path_permissions(&alias,&mode,false));
    assert(mode.mode==0660 && mode.uid==123 && mode.gid==456);
    vfs_path_put(&node);vfs_path_put(&alias);
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-one/stdin",0,&node));
    char link[64]={0};size_t length=0;
    assert(!vfs_path_readlink(&node,link,sizeof(link),&length));
    assert(length==15 && !memcmp(link,"/proc/self/fd/0",15));
    vfs_path_put(&node);
    mode=(struct reliefos_permissions){0600,0,0};
    assert(!vfs_path_new_file(&one,"udev-data",&mode,&node));
    vfs_path_put(&node);
    devtmpfs_device_lifecycle(ns,root);
    devtmpfs_block_reread(&one);
    devtmpfs_mapper_hybrid_image(&one);
    assert(!vfs_mount_unmount(ns,&one));vfs_path_put(&one);
    assert(!vfs_path_lookup(ns,root,root,"/devtmp-two/udev-data",0,&node));
    vfs_path_put(&node);
    assert(!vfs_mount_unmount(ns,&two));vfs_path_put(&two);
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS devtmpfs mount syscall: shared writable device inodes, metadata, fd symlinks and independent mount policy");
}

/** @brief Exercise mounted PTYs through the actual device-open/FD lifecycle.
 * @param ns Real fixture namespace. @param root Its retained root path.
 * @param fs Tmpfs hosting the mountpoints. No asynchronous hardware is used. */
static void devpts_mount_syscalls(struct vfs_namespace *ns, const struct vfs_path *root,
                                  struct tmpfs_super *fs)
{
    const char *invalid[] = {"uid=", "uid=-1", "gid=4294967295", "mode=08",
        "ptmxmode=10000", "max=1048577", "max=-1", "newinstance=1", "unknown=1"};
    struct vfs_mount *detached = NULL;
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(devpts_create_vfs_mount(NULL, 0, invalid[i], 0, 0, &detached) == -EINVAL);
        assert(!detached);
    }
    bool created = false;
    for (int budget = 0; budget < 20; ++budget) {
        test_fail_heap_after = budget;
        int rc = devpts_create_vfs_mount(NULL, 0, NULL, 0, 0, &detached);
        test_fail_heap_after = -1;
        if (!rc) {
            vfs_mount_put(detached);
            created = true;
            break;
        }
        assert(rc == -ENOMEM && !detached);
    }
    assert(created);
    assert(!tmpfs_create(fs, "/pts-one", LINUX_S_IFDIR | 0755, NULL, NULL));
    assert(!tmpfs_create(fs, "/pts-two", LINUX_S_IFDIR | 0755, NULL, NULL));
    assert(!tmpfs_create(fs, "/ptys", LINUX_S_IFDIR | 0755, NULL, NULL));
    assert(!tmpfs_create(fs, "/ptys/pts", LINUX_S_IFDIR | 0755, NULL, NULL));
    struct storage_node directory;
    struct reliefos_permissions device_mode = {0666, 1000, 1000};
    assert(!tmpfs_lookup(fs, "/ptys", &directory));
    assert(!tmpfs_mknod_child(fs, directory.first_cluster, "ptmx", LINUX_S_IFCHR | 0666,
        0x502, &device_mode, NULL));
    assert(!tmpfs_mknod_child(fs, directory.first_cluster, "copied-slave", LINUX_S_IFCHR | 0666,
        136u << 8, &device_mode, NULL));
    assert(!tmpfs_create(fs, "/ptys/link", LINUX_S_IFLNK | 0777, "pts/ptmx", NULL));
    struct task actor = {.pid = 903, .fsuid = 1000, .fsgid = 1000,
        .cap_effective = 1ULL << CAP_SYS_ADMIN};
    devpts_actor = &actor;
    sched_task_limits(&actor)->nofile.rlim_cur = 64;
    vfs_path_get(root, &actor.fs_paths.root);
    vfs_path_get(root, &actor.fs_paths.cwd);
    struct { char source[16], target[32], type[16], options[96]; } user = {
        "devpts", "/pts-one", "devpts", "newinstance,uid=123,gid=456,mode=0620,ptmxmode=0666,max=2"};
    lookup_user_base = (uintptr_t)&user;
    lookup_user_bytes = sizeof(user);
    assert(!scoped_mount_call(ns, &actor, LINUX_SYS_MOUNT, (uintptr_t)user.source,
        (uintptr_t)user.target, (uintptr_t)user.type, MS_NOSUID, (uintptr_t)user.options));
    struct vfs_path one = {0}, two = {0}, first = {0}, second = {0}, slave = {0};
    assert(!vfs_path_lookup(ns, root, root, "/pts-one/ptmx", 0, &one));
    strcpy(user.target, "/pts-two");
    assert(!scoped_mount_call(ns, &actor, LINUX_SYS_MOUNT, (uintptr_t)user.source,
        (uintptr_t)user.target, (uintptr_t)user.type, 0, 0));
    assert(!vfs_path_lookup(ns, root, root, "/pts-two/ptmx", 0, &two));
    struct linux_stat_abi status, other;
    assert(!vfs_path_stat(&one, &status) && (status.st_mode & 0777) == 0666);
    assert(!vfs_path_stat(&two, &other) && (other.st_mode & 0777) == 0);
    assert(status.st_rdev == 0x502 && other.st_rdev == 0x502 && status.st_dev != other.st_dev);
    int master = task_open_device_path(&actor, &one, LINUX_O_RDWR | LINUX_O_NOCTTY, NULL);
    assert(master >= 0);
    uint32_t id = task_pty_fd_for_fd(&actor, master)->pty_id;
    assert(pty_is_devpts(id) && pty_number(id) == 0);
    assert(vfs_path_equal(&task_pty_fd_for_fd(&actor, master)->description->path_ref, &one));
    int another = task_open_device_path(&actor, &two, LINUX_O_RDWR | LINUX_O_NOCTTY, NULL);
    assert(another >= 0);
    uint32_t other_id = task_pty_fd_for_fd(&actor, another)->pty_id;
    assert(id != other_id && pty_number(other_id) == 0);
    assert(!vfs_path_lookup(ns, root, root, "/pts-one/0", 0, &first));
    assert(!vfs_path_lookup(ns, root, root, "/pts-two/0", 0, &second));
    assert(!vfs_path_stat(&first, &status) && status.st_uid == 123 && status.st_gid == 456);
    assert((status.st_mode & 0777) == 0620);
    assert(!vfs_path_stat(&second, &other) && other.st_uid == 1000 && other.st_gid == 1000);
    assert(status.st_rdev == other.st_rdev && status.st_dev != other.st_dev);
    assert(task_open_device_path(&actor, &first, LINUX_O_RDWR | LINUX_O_NOCTTY, NULL) == -EIO);
    assert(!pty_set_lock(id, 0) && !pty_set_lock(other_id, 0));
    int fd = task_open_device_path(&actor, &first, LINUX_O_RDWR | LINUX_O_NOCTTY, NULL);
    assert(fd >= 0 && task_pty_fd_for_fd(&actor, fd)->pty_id == id);
    int other_fd = task_open_device_path(&actor, &second, LINUX_O_RDWR | LINUX_O_NOCTTY, NULL);
    assert(other_fd >= 0 && task_pty_fd_for_fd(&actor, other_fd)->pty_id == other_id);
    assert(pty_write_input(actor.pid, id, "one\n", 4) == 4);
    char input[8] = {0};
    assert(pty_read_input(other_id, input, sizeof(input)) == -EAGAIN);
    assert(pty_read_input(id, input, sizeof(input)) == 4 && !memcmp(input, "one\n", 4));
    assert(!vfs_path_lookup(ns, root, root, "/pts-one", 0, &slave));
    struct vfs_path target = {0}, bound = {0};
    assert(!vfs_path_lookup(ns, root, root, "/ptys/pts", 0, &target));
    assert(!vfs_mount_bind(ns, &slave, &target));
    vfs_path_put(&target);
    assert(!vfs_path_lookup(ns, root, root, "/ptys/pts/0", 0, &bound));
    uint32_t bound_id = 0;
    assert(!devpts_slave_pty(&bound, &bound_id) && bound_id == id);
    vfs_path_put(&bound);
    const char *multiplexors[] = {"/ptys/ptmx", "/ptys/link"};
    for (size_t i = 0; i < sizeof(multiplexors) / sizeof(multiplexors[0]); ++i) {
        assert(!vfs_path_lookup(ns, root, root, multiplexors[i], VFS_LOOKUP_FOLLOW, &bound));
        int alias = task_open_device_path(&actor, &bound, LINUX_O_RDWR, NULL);
        assert(alias >= 0);
        struct task_pty_fd *endpoint = task_pty_fd_for_fd(&actor, alias);
        assert(pty_number(endpoint->pty_id) == 1 && pty_is_devpts(endpoint->pty_id));
        assert(vfs_path_context(&endpoint->description->path_ref) == vfs_path_context(&one));
        task_pty_release_entry(endpoint);
        vfs_path_put(&bound);
    }
    assert(!vfs_path_lookup(ns, root, root, "/ptys/copied-slave", 0, &bound));
    assert(task_open_device_path(&actor, &bound, LINUX_O_RDWR, NULL) == -ENXIO);
    vfs_path_put(&bound);
    assert(!vfs_path_lookup(ns, root, root, "/ptys/pts", 0, &target));
    assert(!vfs_mount_unmount(ns, &target));
    vfs_path_put(&target);
    vfs_path_put(&slave);
    /* Failed option parsing preserves policy and metadata. Remount defaults
     * apply to new slaves, while existing slave owners and modes survive. */
    assert(!vfs_path_lookup(ns, root, root, "/pts-one", 0, &target));
    assert(vfs_path_remount_options(&target, MS_NODEV, "ptmxmode=0600,unknown=1") == -EINVAL);
    assert(!(vfs_path_mount_flags(&one) & MS_NODEV));
    assert(!vfs_path_stat(&one, &status) && (status.st_mode & 07777) == 0666);
    assert(!vfs_path_remount_options(&target, MS_NODEV, ",mode=06720,ptmxmode=01666,max=2,"));
    assert(!vfs_path_stat(&one, &status) && (status.st_mode & 07777) == 01666);
    assert(task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL) == -EACCES);
    assert(task_open_device_path(&actor, &first, LINUX_O_RDWR, NULL) == -EACCES);
    assert(!vfs_path_remount_options(&target, MS_NOSUID, NULL));
    assert(!vfs_path_stat(&one, &status) && (status.st_mode & 07777) == 0);
    int defaults = task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL);
    assert(defaults >= 0);
    assert(!vfs_path_lookup(ns, root, root, "/pts-one/1", 0, &slave));
    assert(!vfs_path_stat(&slave, &status) && (status.st_mode & 07777) == 0600);
    assert(status.st_uid == actor.fsuid && status.st_gid == actor.fsgid);
    task_pty_release_entry(task_pty_fd_for_fd(&actor, defaults));
    vfs_path_put(&slave);
    assert(!vfs_path_stat(&first, &status) && (status.st_mode & 07777) == 0620);
    assert(status.st_uid == 123 && status.st_gid == 456);
    assert(!vfs_path_remount_options(&target, MS_NOSUID,
        "uid=123,gid=456,mode=0620,ptmxmode=0666,max=2"));
    vfs_path_put(&target);
    bool opened = false;
    for (int budget = 0; budget < 20; ++budget) {
        test_fail_heap_after = budget;
        int rc = task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL);
        test_fail_heap_after = -1;
        if (rc >= 0) {
            assert(pty_number(task_pty_fd_for_fd(&actor, rc)->pty_id) == 1);
            task_pty_release_entry(task_pty_fd_for_fd(&actor, rc));
            opened = true;
            break;
        }
        assert(rc == -ENOMEM);
        assert(vfs_path_lookup(ns, root, root, "/pts-one/1", 0, &slave) == -ENOENT);
    }
    assert(opened);
    /* A failed FD reservation must retire the new name and instance quota. */
    sched_task_limits(&actor)->nofile.rlim_cur = 0;
    assert(task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL) == -EMFILE);
    sched_task_limits(&actor)->nofile.rlim_cur = 64;
    assert(vfs_path_lookup(ns, root, root, "/pts-one/1", 0, &slave) == -ENOENT);
    int extra = task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL);
    assert(extra >= 0 && pty_number(task_pty_fd_for_fd(&actor, extra)->pty_id) == 1);
    assert(task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL) == -ENOSPC);
    task_pty_release_entry(task_pty_fd_for_fd(&actor, extra));
    task_pty_release_entry(task_pty_fd_for_fd(&actor, master));
    assert(vfs_path_lookup(ns, root, root, "/pts-one/0", 0, &slave) == -ENOENT);
    assert(task_open_device_path(&actor, &first, LINUX_O_RDWR, NULL) == -EIO);
    assert(!vfs_path_stat(&first, &status) && status.st_nlink == 0);
    assert(pty_read_input(id, input, sizeof(input)) == 0);
    extra = task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL);
    assert(extra >= 0 && pty_number(task_pty_fd_for_fd(&actor, extra)->pty_id) == 1);
    task_pty_release_entry(task_pty_fd_for_fd(&actor, extra));
    task_pty_release_entry(task_pty_fd_for_fd(&actor, fd));
    uint64_t old_ino = status.st_ino;
    /* A retained inode alone must allow index/quota reuse after endpoints close. */
    extra = task_open_device_path(&actor, &one, LINUX_O_RDWR, NULL);
    assert(extra >= 0 && pty_number(task_pty_fd_for_fd(&actor, extra)->pty_id) == 0);
    assert(!vfs_path_lookup(ns, root, root, "/pts-one/0", 0, &slave));
    assert(!vfs_path_stat(&slave, &status) && status.st_ino != old_ino);
    assert(task_open_device_path(&actor, &first, LINUX_O_RDWR, NULL) == -EIO);
    task_pty_release_entry(task_pty_fd_for_fd(&actor, extra));
    vfs_path_put(&slave);
    vfs_path_put(&first);
    /* Ordinary unmount stays busy while endpoints or inode paths are retained. */
    assert(!vfs_path_lookup(ns, root, root, "/pts-two", 0, &target));
    assert(vfs_mount_unmount(ns, &target) == -EBUSY);
    task_pty_release_entry(task_pty_fd_for_fd(&actor, another));
    task_pty_release_entry(task_pty_fd_for_fd(&actor, other_fd));
    vfs_path_put(&second);
    vfs_path_put(&two);
    assert(!vfs_mount_unmount(ns, &target));
    vfs_path_put(&target);
    vfs_path_put(&one);
    assert(!vfs_path_lookup(ns, root, root, "/pts-one", 0, &target));
    assert(!vfs_mount_unmount(ns, &target));
    vfs_path_put(&target);
    vfs_path_put(&actor.fs_paths.root);
    vfs_path_put(&actor.fs_paths.cwd);
    sched_task_pty_release(&actor);
    lookup_user_base = lookup_user_bytes = 0;
    devpts_actor = NULL;
    puts("PASS devpts: independent zero-based indices, metadata, exact device opens, bind identity, max, FD rollback, hangup and reuse");
}

static void runtime_mount_syscalls(struct vfs_namespace *ns,const struct vfs_path *root,struct tmpfs_super *fs)
{
    assert(!tmpfs_create(fs,"/syscall-source",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/syscall-destination",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/syscall-link",LINUX_S_IFLNK|0777,"syscall-destination",NULL));
    struct task actor={.pid=901,.fsuid=1700,.fsgid=2700};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct {char source[64],target[64],type[16],options[80];} user={
        "private source","/syscall-source","tmpfs","size=8192,nr_inodes=16,mode=0700"};
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    uint64_t source=(uintptr_t)user.source,target=(uintptr_t)user.target,type=(uintptr_t)user.type,options=(uintptr_t)user.options;
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,type,0,options)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,type,MS_NOSUID|MS_NODEV|MS_SILENT|MS_MGC_VAL,options));
    struct vfs_path mounted={0};assert(!vfs_path_lookup(ns,root,root,user.target,0,&mounted));
    struct storage_volume *volume=vfs_path_context(&mounted);
    uint32_t id=volume->volume_id;
    assert(volume->tmpfs);
    assert((vfs_path_mount_flags(&mounted)&(MS_RELATIME|MS_NOSUID|MS_NODEV))==(MS_RELATIME|MS_NOSUID|MS_NODEV));
    strcpy(user.options,"data=ordered");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,target,UINT64_MAX,
                            MS_REMOUNT|MS_NOSUID|MS_NODEV,options)==-EINVAL);
    assert(!(vfs_path_mount_flags(&mounted)&MS_RDONLY));
    strcpy(user.options,"size=16384,nr_inodes=32,mode=0755");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,target,UINT64_MAX,
                             MS_REMOUNT|MS_NOSUID|MS_NODEV,options));
    struct reliefos_permissions retained_mode;
    assert(!vfs_path_permissions(&mounted,&retained_mode,false) && retained_mode.mode==0700);
    user.options[0]=0;
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,target,UINT64_MAX,
                             MS_REMOUNT|MS_NOSUID|MS_NODEV,options));
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0)==-EBUSY);
    vfs_path_put(&mounted);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,target,UINT64_MAX,MS_REMOUNT|MS_RDONLY|MS_NOSUID|MS_NODEV|MS_SILENT,0));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&mounted));
    assert(vfs_path_mount_flags(&mounted)&MS_RDONLY);
    assert(vfs_path_mount_flags(&mounted)&MS_RELATIME);vfs_path_put(&mounted);
    strcpy(user.source,"/syscall-source");strcpy(user.target,"/syscall-destination");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,UINT64_MAX,MS_BIND|MS_SILENT,UINT64_MAX));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&mounted));
    assert(vfs_path_context(&mounted)==volume);
    assert((vfs_path_mount_flags(&mounted)&(MS_RDONLY|MS_NOSUID|MS_NODEV))==(MS_RDONLY|MS_NOSUID|MS_NODEV));
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0)==-EBUSY);
    vfs_path_put(&mounted);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,source,0,0,0,0)==-EBUSY);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0));
    assert(volume->ready);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,0,MS_MOVE|MS_SILENT,0));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&mounted));
    assert(vfs_path_context(&mounted)==volume && (vfs_path_mount_flags(&mounted)&MS_RDONLY));vfs_path_put(&mounted);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,0x100,0,0,0)==-EINVAL);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,MNT_FORCE,0,0,0)==-EOPNOTSUPP);
    strcpy(user.source,"/syscall-link");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,source,UMOUNT_NOFOLLOW,0,0,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,source,0,0,0,0));
    assert(!storage_mounted_volume(id) && !actor.lookup_scope.armed);
    strcpy(user.source,"/syscall-source");
    strcpy(user.type,"ext3");
    strcpy(user.options,"data=ordered");
    /* Ordered mode must reach source validation. This source is a directory. */
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,type,0,options)==-ENOTBLK);
    strcpy(user.options,"data=writeback");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,type,0,options)==-EOPNOTSUPP);
    strcpy(user.options,"data=journal");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,type,0,options)==-EOPNOTSUPP);
    strcpy(user.options,"data=ordered,unknown=1");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,type,0,options)==-EOPNOTSUPP);
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    puts("PASS actual mount/remount/MS_MOVE/umount syscalls: scoped objects, capability, busy refs, atime preservation, ignored remount source/type and nofollow");
}

/** @brief Exercise file bind mounts through the actual mount syscall path.
 * @param ns Borrowed test namespace. @param root Held namespace root.
 * @param fs Base tmpfs used for source and destination objects.
 */
static void runtime_file_bind(struct vfs_namespace *ns,const struct vfs_path *root,
                              struct tmpfs_super *fs)
{
    struct {
        char source[32],target[32],moved[32],directory[32],other_directory[32],fifo[32];
    } user={"/file-bind-source","/file-bind-target","/file-bind-moved",
            "/file-bind-directory","/file-bind-other-directory","/file-bind-fifo"};
    assert(!tmpfs_create(fs,user.source,LINUX_S_IFREG|0644,NULL,NULL));
    assert(!tmpfs_create(fs,user.target,LINUX_S_IFREG|0644,NULL,NULL));
    assert(!tmpfs_create(fs,user.moved,LINUX_S_IFREG|0644,NULL,NULL));
    assert(!tmpfs_create(fs,user.directory,LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,user.other_directory,LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,user.fifo,LINUX_S_IFIFO|0644,NULL,NULL));
    struct task actor={.pid=906,.fsuid=1000,.fsgid=1000,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    uint64_t source=(uintptr_t)user.source,target=(uintptr_t)user.target;
    uint64_t moved=(uintptr_t)user.moved,directory=(uintptr_t)user.directory;
    uint64_t other_directory=(uintptr_t)user.other_directory,fifo=(uintptr_t)user.fifo;
    struct vfs_path original={0},covered={0},destination={0},bound={0},found={0};
    assert(!vfs_path_lookup(ns,root,root,user.source,0,&original));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&covered));
    assert(!vfs_path_lookup(ns,root,root,user.moved,0,&destination));
    uint32_t count=0;
    assert(!vfs_path_write(&original,0,"source",6,&count) && count==6);

    for(unsigned recursive=0;recursive<2;++recursive) {
        uint64_t flags=MS_BIND|(recursive ? MS_REC : 0);
        uint64_t next_id=vfs_mount_next_id();
        assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,directory,0,flags,0)==-ENOTDIR);
        assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,directory,target,0,flags,0)==-ENOTDIR);
        assert(vfs_mount_next_id()==next_id);
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,0,flags,0));
        assert(!vfs_path_lookup(ns,root,root,user.target,0,&bound));
        assert(vfs_path_is_mount_root(&bound) && vfs_path_same_inode(&bound,&original));
        assert(!vfs_path_same_inode(&bound,&covered));
        assert(vfs_path_mount_id(&bound)!=vfs_path_mount_id(&original));
        char bytes[8]={0};
        assert(!vfs_path_read(&bound,0,bytes,sizeof(bytes),&count) && count==6 && !memcmp(bytes,"source",6));
        char table[4096];
        assert(!vfs_read_mount_table(ns,root,true,0,table,sizeof(table)-1,&count));table[count]=0;
        assert(strstr(table," /file-bind-source /file-bind-target "));

        struct vfs_namespace snapshot={0};struct vfs_path snapshot_root={0},snapshot_file={0};
        assert(!vfs_namespace_snapshot(&snapshot,ns,NULL,NULL));
        assert(!vfs_namespace_root(&snapshot,&snapshot_root));
        assert(!vfs_path_lookup(&snapshot,&snapshot_root,&snapshot_root,user.target,0,&snapshot_file));
        assert(vfs_path_is_mount_root(&snapshot_file) && vfs_path_same_inode(&snapshot_file,&original));
        vfs_path_put(&snapshot_file);vfs_path_put(&snapshot_root);
        assert(!vfs_namespace_destroy(&snapshot));

        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,target,0,MS_BIND|MS_REMOUNT|MS_RDONLY,0));
        assert(vfs_path_mount_flags(&bound)&MS_RDONLY);
        assert(syscall_open_object(ns,&actor,LINUX_AT_FDCWD,target,LINUX_O_WRONLY,0)==-EROFS);
        assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,target,directory,0,MS_MOVE,0)==-EINVAL);
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,target,moved,0,MS_MOVE,0));
        assert(!vfs_path_lookup(ns,root,root,user.target,0,&found));
        assert(vfs_path_equal(&found,&covered));vfs_path_put(&found);
        assert(!vfs_path_lookup(ns,root,root,user.moved,0,&found));
        assert(vfs_path_equal(&found,&bound));vfs_path_put(&found);vfs_path_put(&bound);
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,moved,0,0,0,0));
        assert(!vfs_path_lookup(ns,root,root,user.moved,0,&found));
        assert(vfs_path_equal(&found,&destination));vfs_path_put(&found);
    }
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,fifo,0,MS_BIND,0));
    assert(!vfs_path_lookup(ns,root,root,user.fifo,0,&bound));
    assert(vfs_path_same_inode(&bound,&original));vfs_path_put(&bound);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,fifo,0,0,0,0));
    assert(!vfs_path_lookup(ns,root,root,user.fifo,0,&found));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,fifo,target,0,MS_BIND,0));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&bound));
    assert(vfs_path_same_inode(&bound,&found));vfs_path_put(&bound);vfs_path_put(&found);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,directory,other_directory,0,MS_BIND,0));
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,other_directory,target,0,MS_MOVE,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,other_directory,0,0,0,0));
    vfs_path_put(&original);vfs_path_put(&covered);vfs_path_put(&destination);
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS file bind: recursive and ordinary, type checks, identity, mountinfo, snapshot, remount, move and unmount");
}

/** @brief Check root-scoped propagation changes and unbindable bind pruning.
 * @param ns Borrowed test namespace. @param root Retained namespace root.
 * @param actor Privileged task with the fixture paths.
 * @param source Writable user-path slot for the bind source.
 * @param target Writable user-path slot for the mount/bind target.
 * @param peer Held original bindable sibling for inode comparison.
 */
static void runtime_unbindable(struct vfs_namespace *ns,const struct vfs_path *root,
                               struct task *actor,char *source,char *target,
                               const struct vfs_path *peer)
{
    const uint64_t from=(uintptr_t)source,to=(uintptr_t)target;
    const uint64_t ignored=UINT64_MAX;
    strcpy(target,"/rbind-source/view");
    assert(scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_PRIVATE,ignored)==-EINVAL);
    strcpy(target,"/rbind-source/view/child");
    assert(scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_UNBINDABLE|MS_PRIVATE,ignored)==-EINVAL);
    actor->cap_effective=0;
    assert(scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_UNBINDABLE,ignored)==-EPERM);
    actor->cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(!scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_UNBINDABLE|MS_REC,ignored));
    assert(!scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_PRIVATE,ignored));
    char table[3072];uint32_t count=0;
    assert(!vfs_read_mount_table(ns,root,true,0,table,sizeof(table)-1,&count));table[count]=0;
    assert(strstr(table," /rbind-source/view/child rw,nosuid - tmpfs "));
    assert(strstr(table," /rbind-source/view/child/deep rw,nodev unbindable - tmpfs "));
    assert(!scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_UNBINDABLE,ignored));
    /* Making an already nonshared mount a slave preserves its type. */
    assert(!scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_SLAVE,ignored));

    strcpy(source,"/rbind-source/view/child");strcpy(target,"/rbind-target");
    uint64_t before=vfs_mount_next_id();
    for(unsigned i=0;i<2;++i)
        assert(scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,from,to,ignored,MS_BIND|(i ? MS_REC : 0),ignored)==-EINVAL);
    assert(vfs_mount_next_id()==before);
    strcpy(source,"/rbind-source/view");
    assert(!scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,from,to,ignored,MS_BIND|MS_REC,ignored));
    assert(vfs_mount_next_id()==before+2);
    struct vfs_path found={0};
    assert(vfs_path_lookup(ns,root,root,"/rbind-target/child/deep",0,&found)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,root,"/rbind-target/peer",0,&found));
    assert(vfs_path_same_inode(&found,peer));
    assert(!vfs_mount_unmount(ns,&found));vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,target,0,&found));
    assert(!vfs_mount_unmount(ns,&found));vfs_path_put(&found);

    strcpy(target,"/rbind-source/view/child");
    assert(!scoped_mount_call(ns,actor,LINUX_SYS_MOUNT,ignored,to,ignored,MS_PRIVATE|MS_REC,ignored));
    assert(!vfs_read_mount_table(ns,root,true,0,table,sizeof(table)-1,&count));table[count]=0;
    assert(!strstr(table," unbindable - "));
    puts("PASS mount propagation types: root and capability checks, recursive private, unbindable mountinfo and bind pruning");
}

/** @brief Verify statx mount metadata against mountinfo, including a bind of the same inode.
 * @param ns Test-owned namespace. @param actor Calling task with held root and cwd.
 */
static void runtime_statx_mount_metadata(struct vfs_namespace *ns,struct task *actor)
{
    struct {
        const char source[32],bind[32],mounted[40],empty[1];
        struct linux_statx result;
    } user={"/rbind-source/view","/rbind-target","/rbind-source/view/child","",{0}};
    const char *mountpoints[]={"/",user.bind,user.mounted};
    uint64_t ids[3]={0};char table[6144];uint32_t count=0;
    assert(!vfs_read_mount_table(ns,&actor->fs_paths.root,true,0,table,sizeof(table)-1,&count));table[count]=0;
    for(const char *row=table;*row;) {
        char point[128];uint64_t id;
        assert(sscanf(row,"%" SCNu64 " %*s %*s %*s %127s",&id,point)==2);
        for(unsigned i=0;i<3;++i)if(!strcmp(point,mountpoints[i]))ids[i]=id;
        row=strchr(row,'\n');assert(row);++row;
    }
    assert(ids[0] && ids[1] && ids[2] && ids[0]!=ids[1]);
    const uint64_t root_attr=LINUX_STATX_ATTR_MOUNT_ROOT;
    const uint32_t mask=LINUX_STATX_TYPE|LINUX_STATX_INO|LINUX_STATX_MNT_ID;
    const uint32_t unique=0x00004000u; /* STATX_MNT_ID_UNIQUE, not implemented. */
    const uint32_t flags=LINUX_AT_NO_AUTOMOUNT|LINUX_AT_STATX_DONT_SYNC;
    uintptr_t previous_base=lookup_user_base;size_t previous_bytes=lookup_user_bytes;
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    const uint64_t out=(uintptr_t)&user.result;
    assert(!syscall_metadata(ns,actor,LINUX_SYS_STATX,LINUX_AT_FDCWD,(uintptr_t)user.source,flags,mask,out));
    assert((user.result.stx_mask&mask)==mask && user.result.stx_mnt_id==ids[0]);
    assert((user.result.stx_attributes_mask&root_attr) && !(user.result.stx_attributes&root_attr));
    struct linux_statx source=user.result;
    assert(!syscall_metadata(ns,actor,LINUX_SYS_STATX,LINUX_AT_FDCWD,(uintptr_t)user.bind,flags,mask|unique,out));
    assert((user.result.stx_mask&(mask|unique))==mask && user.result.stx_mnt_id==ids[1]);
    assert((user.result.stx_attributes_mask&root_attr) && (user.result.stx_attributes&root_attr));
    assert(user.result.stx_ino==source.stx_ino && user.result.stx_dev_major==source.stx_dev_major &&
           user.result.stx_dev_minor==source.stx_dev_minor);
    assert(!syscall_metadata(ns,actor,LINUX_SYS_STATX,LINUX_AT_FDCWD,(uintptr_t)user.mounted,flags,unique,out));
    assert((user.result.stx_mask&(LINUX_STATX_MNT_ID|unique))==LINUX_STATX_MNT_ID &&
           user.result.stx_mnt_id==ids[2]);
    assert((user.result.stx_attributes_mask&root_attr) && (user.result.stx_attributes&root_attr));

    int fd=syscall_open_object(ns,actor,LINUX_AT_FDCWD,(uintptr_t)user.bind,LINUX_O_PATH,0);
    assert(fd>=0);
    assert(!syscall_metadata(ns,actor,LINUX_SYS_STATX,fd,0,LINUX_AT_EMPTY_PATH,0,out));
    struct linux_statx expected=user.result;user.result=(struct linux_statx){0};
    assert((expected.stx_attributes_mask&root_attr) && (expected.stx_attributes&root_attr));
    assert(expected.stx_ino==source.stx_ino);
    assert((expected.stx_mask&LINUX_STATX_MNT_ID) && expected.stx_mnt_id==ids[1]);

    struct trap_frame frame={.rax=LINUX_SYS_STATX,.rdi=fd,.rsi=(uintptr_t)user.empty,
        .rdx=LINUX_AT_EMPTY_PATH,.r8=out};
    task_lookup_scope_begin(actor,&frame);statx_wait_output=out;
    assert(syscall_metadata(ns,actor,frame.rax,frame.rdi,frame.rsi,frame.rdx,frame.r10,frame.r8)==
           KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(!user.result.stx_attributes_mask);
    statx_wait_output=0;access_stat_failure=true;
    task_lookup_scope_begin(actor,&frame);
    assert(!syscall_metadata(ns,actor,frame.rax,frame.rdi,frame.rsi,frame.rdx,frame.r10,frame.r8));
    assert(!memcmp(&user.result,&expected,sizeof(expected)));
    access_stat_failure=false;task_lookup_scope_cancel(actor);task_discard_file_fd(actor,fd);

    struct task_file *anonymous;
    fd=task_allocate_fd(actor,3,&anonymous);
    assert(fd>=0);anonymous->node.type=RELIEFOS_FS_TYPE_FILE;
    assert(!syscall_metadata(ns,actor,LINUX_SYS_STATX,fd,0,LINUX_AT_EMPTY_PATH,mask,out));
    assert((user.result.stx_attributes_mask&root_attr) && !(user.result.stx_attributes&root_attr));
    assert(!(user.result.stx_mask&LINUX_STATX_MNT_ID) && !user.result.stx_mnt_id);
    task_discard_file_fd(actor,fd);
    lookup_user_base=previous_base;lookup_user_bytes=previous_bytes;
    puts("PASS statx mount metadata: mountinfo IDs, bind identity, O_PATH and cached copyout");
}

/** @brief Clone only the selected directory's mount topology, or publish none of it.
 * @param ns Borrowed test-owned namespace. @param root Held root in that namespace.
 * @param fs Base tmpfs in which to prepare the source, target and sibling points.
 */
static void runtime_recursive_bind(struct vfs_namespace *ns,const struct vfs_path *root,
                                   struct tmpfs_super *fs)
{
    const char *directories[]={"/rbind-source","/rbind-source/view","/rbind-source/view/child",
        "/rbind-source/view/peer","/rbind-source/outside","/rbind-target"};
    for(unsigned i=0;i<sizeof(directories)/sizeof(directories[0]);++i)
        assert(!tmpfs_create(fs,directories[i],LINUX_S_IFDIR|0755,NULL,NULL));
    const char *original_names[]={"/rbind-source/view/child","/rbind-source/view/child/deep",
        "/rbind-source/view/peer","/rbind-source/outside"};
    const uint64_t flags[]={MS_NOSUID,MS_NODEV,MS_NOEXEC,0};
    struct vfs_path original[4]={0},point={0};
    const struct reliefos_permissions mode={0755,1000,1000};
    for(unsigned i=0;i<4;++i) {
        struct vfs_mount *mount=NULL;
        assert(!vfs_path_lookup(ns,root,root,original_names[i],0,&point));
        assert(!storage_new_tmpfs_mount("rbind fixture",flags[i],NULL,1000,1000,&mount));
        assert(!vfs_mount_attach(ns,mount,&point));
        vfs_path_put(&point);vfs_mount_put(mount);
        assert(!vfs_path_lookup(ns,root,root,original_names[i],0,&original[i]));
        if(!i)assert(!vfs_path_create_node(&original[i],"deep",LINUX_S_IFDIR,&mode,NULL,NULL));
    }
    struct task actor={.pid=902,.fsuid=1000,.fsgid=1000,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct {char source[48],target[48];} user={"/rbind-source/view","/rbind-target"};
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    uint64_t source=(uintptr_t)user.source,target=(uintptr_t)user.target;
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&point));
    const uint64_t next_id=vfs_mount_next_id();
    bool attached=false;
    for(int budget=0;budget<64;++budget) {
        test_fail_heap_after=budget;
        int64_t rc=scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,UINT64_MAX,
                                    MS_BIND|MS_REC,UINT64_MAX);
        test_fail_heap_after=-1;
        if(!rc){attached=true;break;}
        assert(rc==-ENOMEM);
        struct vfs_path unchanged={0};
        assert(vfs_mount_next_id()==next_id && !actor.lookup_scope.armed);
        assert(!vfs_path_lookup(ns,root,root,user.target,0,&unchanged));
        assert(vfs_path_equal(&unchanged,&point));vfs_path_put(&unchanged);
    }
    assert(attached && vfs_mount_next_id()==next_id+4);
    struct vfs_path bound={0},copy[3]={0};
    const char *copy_names[]={"/rbind-target/child","/rbind-target/child/deep","/rbind-target/peer"};
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&bound));
    for(unsigned i=0;i<3;++i) {
        assert(!vfs_path_lookup(ns,root,root,copy_names[i],0,&copy[i]));
        assert(vfs_path_same_inode(&copy[i],&original[i]));
        assert(vfs_path_mount_id(&copy[i])!=vfs_path_mount_id(&original[i]));
        assert(vfs_path_mount_flags(&copy[i])==vfs_path_mount_flags(&original[i]));
    }
    assert(vfs_path_lookup(ns,root,root,"/rbind-target/outside",0,&(struct vfs_path){0})==-ENOENT);
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    runtime_statx_mount_metadata(ns,&actor);
    assert(vfs_mount_unmount(ns,&bound)==-EBUSY);
    assert(!vfs_mount_unmount(ns,&copy[1]));vfs_path_put(&copy[1]);
    assert(!vfs_mount_unmount(ns,&copy[0]));vfs_path_put(&copy[0]);
    assert(!vfs_mount_unmount(ns,&copy[2]));vfs_path_put(&copy[2]);
    assert(!vfs_mount_unmount(ns,&bound));vfs_path_put(&bound);
    runtime_unbindable(ns,root,&actor,user.source,user.target,&original[2]);
    for(unsigned i=4;i>0;--i) {
        assert(!vfs_mount_unmount(ns,&original[i-1]));vfs_path_put(&original[i-1]);
    }
    vfs_path_put(&point);vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS recursive bind: subdirectory boundary, sibling/nested topology, distinct policies and OOM rollback");
}

/** @brief Read one optional numeric mountinfo field from an exact mountpoint.
 * @param ns Borrowed namespace. @param root Retained mount table viewer root.
 * @param point Expected absolute mountpoint, with no mountinfo escapes.
 * @param tag Optional field prefix, including a leading space and colon.
 * @return The parsed group ID or zero if the field is absent.
 */
static unsigned long long fixture_mount_tag(struct vfs_namespace *ns,const struct vfs_path *root,
                                             const char *point,const char *tag)
{
    char table[6144],field[128];uint32_t count=0;
    assert(!vfs_read_mount_table(ns,root,true,0,table,sizeof(table)-1,&count));table[count]=0;
    for(char *row=table;*row;) {
        char *end=strchr(row,'\n');assert(end);*end=0;
        assert(sscanf(row,"%*s %*s %*s %*s %127s",field)==1);
        if(!strcmp(field,point)) {
            char *separator=strstr(row," - ");assert(separator);*separator=0;
            const char *found=strstr(row,tag);
            return found ? strtoull(found+strlen(tag),NULL,10) : 0;
        }
        row=end+1;
    }
    assert(!"missing mountinfo row");return 0;
}

/** @brief Read a fixture mount's peer group. @param ns Borrowed namespace.
 * @param root Retained viewer root. @param point Absolute mountpoint.
 * @return Group ID or zero for a nonshared mount.
 */
static unsigned long long fixture_shared_id(struct vfs_namespace *ns,const struct vfs_path *root,
                                             const char *point)
{
    return fixture_mount_tag(ns,root,point," shared:");
}

/** @brief Exercise shared groups and propagated mount transactions via actual paths.
 * @param ns Borrowed fixture namespace. @param root Retained namespace root.
 */
static void runtime_shared_mounts(struct vfs_namespace *ns,const struct vfs_path *root)
{
    assert(!vfs_kernel_mkdir(ns,"/shared-a",0755));
    assert(!vfs_kernel_mkdir(ns,"/shared-b",0755));
    assert(!vfs_kernel_mkdir(ns,"/shared-narrow",0755));
    assert(!vfs_kernel_mkdir(ns,"/shared-source",0755));
    assert(!vfs_kernel_mkdir(ns,"/shared-source-copy",0755));
    struct task actor={.pid=908,.fsuid=1000,.fsgid=1000,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct {char source[64],target[64],type[8];} user={"shared fixture","/shared-a","tmpfs"};
    const uint64_t from=(uintptr_t)user.source,to=(uintptr_t)user.target,type=(uintptr_t)user.type;
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/shared-a/p",0755));
    assert(!vfs_kernel_mkdir(ns,"/shared-a/outside",0755));
    assert(!vfs_kernel_mkdir(ns,"/shared-a/p/event",0755));
    assert(!vfs_kernel_mkdir(ns,"/shared-a/covered",0755));
    strcpy(user.target,"/shared-a/covered");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/shared-a/covered/local",0755));
    strcpy(user.target,"/shared-a");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,to,UINT64_MAX,MS_SHARED,UINT64_MAX));
    unsigned long long group=fixture_shared_id(ns,root,"/shared-a");assert(group);
    strcpy(user.source,"/shared-a");strcpy(user.target,"/shared-b");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,UINT64_MAX,MS_BIND,0));
    strcpy(user.source,"/shared-a/p");strcpy(user.target,"/shared-narrow");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,UINT64_MAX,MS_BIND,0));
    assert(fixture_shared_id(ns,root,"/shared-b")==group && fixture_shared_id(ns,root,"/shared-narrow")==group);

    struct vfs_path a={0},b={0},point={0},found={0};struct vfs_mount *mount=NULL;
    struct reliefos_permissions file_mode={0644,1000,1000};
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/p",0,&point));
    assert(!vfs_path_create_node(&point,"file-source",LINUX_S_IFREG,&file_mode,NULL,&a));
    assert(!vfs_path_create_node(&point,"file-target",LINUX_S_IFREG,&file_mode,NULL,NULL));
    vfs_path_put(&point);
    struct vfs_namespace snapshot={0};struct vfs_path snapshot_root={0};
    assert(!vfs_namespace_snapshot(&snapshot,ns,NULL,NULL));
    assert(!vfs_namespace_root(&snapshot,&snapshot_root));
    strcpy(user.source,"/shared-a/p/file-source");strcpy(user.target,"/shared-a/p/file-target");
    uint64_t origin_generation=ns->mount_generation,snapshot_generation=snapshot.mount_generation;
    test_fail_heap_after=0;
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND|MS_REC,0)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(ns->mount_generation==origin_generation && snapshot.mount_generation==snapshot_generation);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND|MS_REC,0));
    assert(ns->mount_generation!=origin_generation && snapshot.mount_generation!=snapshot_generation);
    const char *file_peers[]={"/shared-a/p/file-target","/shared-b/p/file-target","/shared-narrow/file-target"};
    for(unsigned i=0;i<sizeof(file_peers)/sizeof(file_peers[0]);++i) {
        assert(!vfs_path_lookup(ns,root,root,file_peers[i],0,&found));
        assert(vfs_path_is_mount_root(&found) && vfs_path_same_inode(&found,&a));
        uint64_t original_id=vfs_path_mount_id(&found);vfs_path_put(&found);
        assert(!vfs_path_lookup(&snapshot,&snapshot_root,&snapshot_root,file_peers[i],0,&found));
        assert(vfs_path_is_mount_root(&found) && vfs_path_same_inode(&found,&a));
        assert(vfs_path_mount_id(&found)!=original_id);vfs_path_put(&found);
    }
    origin_generation=ns->mount_generation;snapshot_generation=snapshot.mount_generation;
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(ns->mount_generation!=origin_generation && snapshot.mount_generation!=snapshot_generation);
    for(unsigned i=0;i<sizeof(file_peers)/sizeof(file_peers[0]);++i) {
        assert(!vfs_path_lookup(&snapshot,&snapshot_root,&snapshot_root,file_peers[i],0,&found));
        assert(!vfs_path_is_mount_root(&found) && !vfs_path_same_inode(&found,&a));
        vfs_path_put(&found);
    }
    vfs_path_put(&a);vfs_path_put(&snapshot_root);
    assert(!vfs_namespace_destroy(&snapshot));

    strcpy(user.target,"/shared-b/covered");
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/covered",0,&a));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&point));
    assert(!storage_new_tmpfs_mount("stacked event",0,NULL,1000,1000,&mount));
    struct vfs_path detached={0};
    assert(!vfs_mount_detached_root(mount,&detached));
    const uint64_t covered_id=vfs_mount_next_id(),covered_peer_id=vfs_mount_next_peer_id();
    test_fail_heap_after=1;
    assert(vfs_mount_attach(ns,mount,&point)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(vfs_mount_next_id()==covered_id && vfs_mount_next_peer_id()==covered_peer_id);
    assert(!vfs_path_lookup(ns,root,&detached,".",0,&found));
    assert(vfs_path_equal(&detached,&found));vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/covered",0,&found));
    assert(vfs_path_equal(&a,&found));vfs_path_put(&found);
    assert(!vfs_mount_attach(ns,mount,&point));
    vfs_path_put(&detached);vfs_mount_put(mount);vfs_path_put(&point);
    assert(vfs_mount_next_id()==covered_id+2 && vfs_mount_next_peer_id()==covered_peer_id+1);
    assert(!vfs_kernel_mkdir(ns,"/shared-b/covered/incoming",0755));
    assert(vfs_path_lookup(ns,root,root,"/shared-a/covered/incoming",0,&found)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/covered",0,&found));
    assert(vfs_path_equal(&a,&found));vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&b));
    struct vfs_path interior={0};
    vfs_path_get(&a.mount->point,&interior);
    assert(vfs_path_same_inode(&interior,&b));vfs_path_put(&b);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0)==-EBUSY);
    vfs_path_put(&interior);
    /* A held path to the unrelated top mount is not a busy reference on
     * the inserted event. Unmount removes only the event, not the cover. */
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/covered/local",0,&found));vfs_path_put(&found);
    assert(vfs_path_lookup(ns,root,root,"/shared-a/covered/incoming",0,&found)==-ENOENT);
    vfs_path_put(&a);
    strcpy(user.target,"/shared-a/covered");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));

    assert(!vfs_path_lookup(ns,root,root,"/shared-a/outside",0,&point));
    assert(!storage_new_tmpfs_mount("shared event",0,NULL,1000,1000,&mount));
    const uint64_t next_id=vfs_mount_next_id(),peer_id=vfs_mount_next_peer_id();
    test_fail_heap_after=1;
    assert(vfs_mount_attach(ns,mount,&point)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(vfs_mount_next_id()==next_id && vfs_mount_next_peer_id()==peer_id);
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/outside",0,&found));
    assert(vfs_path_equal(&found,&point));vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,"/shared-b/outside",0,&found));
    assert(vfs_path_same_inode(&found,&point));vfs_path_put(&found);
    assert(!vfs_mount_attach(ns,mount,&point));vfs_mount_put(mount);vfs_path_put(&point);
    assert(vfs_mount_next_id()==next_id+2);
    unsigned long long event=fixture_shared_id(ns,root,"/shared-a/outside");
    assert(event && event!=group && fixture_shared_id(ns,root,"/shared-b/outside")==event);
    assert(vfs_path_lookup(ns,root,root,"/shared-narrow/outside",0,&found)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,root,"/shared-b/outside",0,&b));
    strcpy(user.target,"/shared-a/outside");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0)==-EBUSY);
    vfs_path_put(&b);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(!vfs_path_lookup(ns,root,root,"/shared-b/outside",0,&b));
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/outside",0,&a));
    assert(vfs_path_same_inode(&a,&b));vfs_path_put(&a);vfs_path_put(&b);
    assert(!vfs_kernel_mkdir(ns,"/shared-b/outside/after",0755));

    strcpy(user.source,"shared source");strcpy(user.target,"/shared-source");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/shared-source/child",0755));
    strcpy(user.target,"/shared-source/child");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/shared-source/child/nested",0755));
    assert(!vfs_path_lookup(ns,root,root,"/shared-source",0,&a));
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/p/event",0,&point));
    const uint64_t bind_id=vfs_mount_next_id(),bind_peer_id=vfs_mount_next_peer_id();
    /* The first tree and one receiver tree fit, but not the final receiver. */
    test_fail_heap_after=8;
    assert(vfs_mount_bind_recursive(ns,&a,&point)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(vfs_mount_next_id()==bind_id && vfs_mount_next_peer_id()==bind_peer_id);
    assert(!fixture_shared_id(ns,root,"/shared-source"));
    assert(vfs_path_lookup(ns,root,root,"/shared-a/p/event/child",0,&found)==-ENOENT);
    assert(vfs_path_lookup(ns,root,root,"/shared-b/p/event/child",0,&found)==-ENOENT);
    assert(vfs_path_lookup(ns,root,root,"/shared-narrow/event/child",0,&found)==-ENOENT);
    vfs_path_put(&point);vfs_path_put(&a);
    strcpy(user.source,"/shared-source");strcpy(user.target,"/shared-a/p/event");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,UINT64_MAX,MS_BIND|MS_REC,0));
    unsigned long long child=fixture_shared_id(ns,root,"/shared-a/p/event/child");
    assert(child && child==fixture_shared_id(ns,root,"/shared-b/p/event/child") &&
        child==fixture_shared_id(ns,root,"/shared-narrow/event/child"));
    assert(!fixture_shared_id(ns,root,"/shared-source/child"));
    strcpy(user.source,"nested event");strcpy(user.target,"/shared-narrow/event/child/nested");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    assert(!vfs_path_lookup(ns,root,root,"/shared-a/p/event/child/nested",0,&a));
    assert(!vfs_path_lookup(ns,root,root,"/shared-b/p/event/child/nested",0,&b));
    assert(vfs_path_same_inode(&a,&b));vfs_path_put(&a);
    strcpy(user.target,"/shared-a/p/event");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,MNT_DETACH,0,0,0));
    assert(vfs_path_lookup(ns,root,root,"/shared-b/p/event/child",0,&found)==-ENOENT);
    assert(vfs_path_lookup(ns,root,root,"/shared-narrow/event/child",0,&found)==-ENOENT);
    assert(!vfs_path_namespace(&b));vfs_path_put(&b);
    while(vfs_reclaim_mounts(32)){}

    for(unsigned lazy=0;lazy<2;++lazy) {
        strcpy(user.source,"peer with local child");strcpy(user.target,"/shared-a/p/event");
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
        assert(!vfs_kernel_mkdir(ns,"/shared-b/p/event/local",0755));
        strcpy(user.target,"/shared-b/p/event");
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_PRIVATE,0));
        strcpy(user.target,"/shared-b/p/event/local");
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
        strcpy(user.source,"/shared-a/p/event");strcpy(user.target,"/shared-source-copy");
        assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_MOVE,0)==-EINVAL);
        strcpy(user.target,"/shared-a/p/event");
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,lazy ? MNT_DETACH : 0,0,0,0));
        assert(vfs_path_lookup(ns,root,root,"/shared-a/p/event/local",0,&found)==-ENOENT);
        assert(vfs_path_lookup(ns,root,root,"/shared-narrow/event/local",0,&found)==-ENOENT);
        assert(!vfs_path_lookup(ns,root,root,"/shared-b/p/event/local",0,&b));vfs_path_put(&b);
        assert(!vfs_kernel_mkdir(ns,"/shared-b/p/event/still-writable",0755));
        while(vfs_reclaim_mounts(32)){}
        strcpy(user.target,"/shared-b/p/event/local");
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
        strcpy(user.target,"/shared-b/p/event");
        if(!lazy) {
            /* A last live replica still has to check native backing users. */
            struct storage_inode_ref *pin=NULL;
            assert(!vfs_path_lookup(ns,root,root,user.target,0,&b));
            assert(!storage_inode_get(vfs_path_node(&b),&pin) && pin);vfs_path_put(&b);
            assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0)==-EBUSY);
            assert(!storage_inode_put(pin));
        }
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
        while(vfs_reclaim_mounts(32)){}
    }

    strcpy(user.source,"/shared-source");strcpy(user.target,"/shared-source");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED|MS_REC,0));
    unsigned long long source_group=fixture_shared_id(ns,root,"/shared-source");
    unsigned long long source_child=fixture_shared_id(ns,root,"/shared-source/child");
    assert(source_group && source_child && source_group!=source_child);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED|MS_REC,0));
    assert(fixture_shared_id(ns,root,"/shared-source")==source_group);
    assert(fixture_shared_id(ns,root,"/shared-source/child")==source_child);
    strcpy(user.target,"/shared-source-copy");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND|MS_REC,0));
    assert(fixture_shared_id(ns,root,"/shared-source-copy")==source_group);
    assert(fixture_shared_id(ns,root,"/shared-source-copy/child")==source_child);
    strcpy(user.target,"/shared-source/child");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(vfs_path_lookup(ns,root,root,"/shared-source-copy/child/nested",0,&found)==-ENOENT);

    strcpy(user.target,"/shared-b");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_PRIVATE,0));
    assert(!fixture_shared_id(ns,root,"/shared-b") && fixture_shared_id(ns,root,"/shared-a")==group);
    const char *cleanup[]={"/shared-source-copy","/shared-source","/shared-narrow","/shared-b","/shared-a"};
    for(unsigned i=0;i<sizeof(cleanup)/sizeof(cleanup[0]);++i) {
        strcpy(user.target,cleanup[i]);
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    }
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS shared propagation: bounded peers, covered receiver insertion, rollback, busy peers and recursive detach");
}

/** @brief Verify one-way and transitive mount propagation through slave groups.
 * @param ns Borrowed fixture namespace. @param root Retained namespace root.
 */
static void runtime_slave_mounts(struct vfs_namespace *ns,const struct vfs_path *root)
{
    const char *outer[]={"/slave-a","/slave-b","/slave-c","/slave-d","/slave-source","/slave-peer"};
    for(unsigned i=0;i<sizeof(outer)/sizeof(outer[0]);++i)assert(!vfs_kernel_mkdir(ns,outer[i],0755));
    struct task actor={.pid=909,.fsuid=1000,.fsgid=1000,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct {char source[64],target[64],type[8];} user={"slave fixture","/slave-a","tmpfs"};
    const uint64_t from=(uintptr_t)user.source,to=(uintptr_t)user.target,type=(uintptr_t)user.type;
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED,0));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,to,UINT64_MAX,MS_SLAVE,UINT64_MAX));
    assert(!fixture_shared_id(ns,root,"/slave-a") && !fixture_mount_tag(ns,root,"/slave-a"," master:"));

    const char *child[]={"/slave-a/old","/slave-a/event","/slave-a/rec","/slave-a/local","/slave-a/late",
        "/slave-a/narrow","/slave-a/narrow/slot","/slave-a/post-cover"};
    for(unsigned i=0;i<sizeof(child)/sizeof(child[0]);++i)assert(!vfs_kernel_mkdir(ns,child[i],0755));
    strcpy(user.target,"/slave-a/old");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    strcpy(user.target,"/slave-a");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED|MS_REC,0));
    const unsigned long long upstream=fixture_shared_id(ns,root,"/slave-a");
    strcpy(user.source,"/slave-a");strcpy(user.target,"/slave-b");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND|MS_REC,0));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SLAVE|MS_REC,0));
    assert(!fixture_shared_id(ns,root,"/slave-b") && !fixture_shared_id(ns,root,"/slave-b/old"));
    assert(fixture_mount_tag(ns,root,"/slave-b/old"," master:")==fixture_shared_id(ns,root,"/slave-a/old"));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED,0));
    const unsigned long long middle=fixture_shared_id(ns,root,"/slave-b");
    assert(middle && middle!=upstream && fixture_mount_tag(ns,root,"/slave-b"," master:")==upstream);
    strcpy(user.source,"/slave-b");strcpy(user.target,"/slave-c");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND,0));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SLAVE,0));
    strcpy(user.source,"/slave-c");strcpy(user.target,"/slave-d");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND,0));
    assert(!fixture_shared_id(ns,root,"/slave-c") && !fixture_shared_id(ns,root,"/slave-d"));
    assert(fixture_mount_tag(ns,root,"/slave-c"," master:")==middle);
    assert(fixture_mount_tag(ns,root,"/slave-d"," master:")==middle);

    strcpy(user.target,"/slave-c/local");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/slave-c/local/only",0755));
    struct vfs_path a={0},b={0},found={0};
    assert(vfs_path_lookup(ns,root,root,"/slave-a/local/only",0,&found)==-ENOENT);
    assert(vfs_path_lookup(ns,root,root,"/slave-b/local/only",0,&found)==-ENOENT);
    assert(vfs_path_lookup(ns,root,root,"/slave-d/local/only",0,&found)==-ENOENT);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));

    strcpy(user.target,"/slave-a/event");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    const unsigned long long up_event=fixture_shared_id(ns,root,"/slave-a/event");
    const unsigned long long mid_event=fixture_shared_id(ns,root,"/slave-b/event");
    assert(up_event && mid_event && up_event!=mid_event);
    assert(fixture_mount_tag(ns,root,"/slave-b/event"," master:")==up_event);
    assert(fixture_mount_tag(ns,root,"/slave-c/event"," master:")==mid_event);
    assert(fixture_mount_tag(ns,root,"/slave-d/event"," master:")==mid_event);
    assert(!vfs_path_lookup(ns,root,root,"/slave-d/event",0,&b));
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0)==-EBUSY);
    vfs_path_put(&b);
    assert(!vfs_kernel_mkdir(ns,"/slave-a/event/down",0755));
    strcpy(user.target,"/slave-b/event/down");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/slave-c/event/down/only",0755));
    assert(vfs_path_lookup(ns,root,root,"/slave-a/event/down/only",0,&found)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,root,"/slave-d/event/down/only",0,&b));vfs_path_put(&b);
    strcpy(user.target,"/slave-c/event/down");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(!vfs_path_lookup(ns,root,root,"/slave-b/event/down/only",0,&b));vfs_path_put(&b);
    strcpy(user.target,"/slave-b/event/down");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(vfs_path_lookup(ns,root,root,"/slave-d/event/down/only",0,&found)==-ENOENT);
    strcpy(user.target,"/slave-a/event");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(vfs_path_lookup(ns,root,root,"/slave-d/event/down",0,&found)==-ENOENT);

    strcpy(user.target,"/slave-a/post-cover");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/slave-a/post-cover/incoming",0755));
    strcpy(user.target,"/slave-d/post-cover");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/slave-d/post-cover/local",0755));
    strcpy(user.target,"/slave-a/post-cover");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(!vfs_path_lookup(ns,root,root,"/slave-d/post-cover/local",0,&b));vfs_path_put(&b);
    strcpy(user.target,"/slave-d/post-cover");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(vfs_path_lookup(ns,root,root,"/slave-d/post-cover/incoming",0,&found)==-ENOENT);

    strcpy(user.target,"/slave-source");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/slave-source/child",0755));
    strcpy(user.target,"/slave-source/child");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/slave-source/child/inside",0755));
    strcpy(user.target,"/slave-source");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED|MS_REC,0));
    /* A slave's local stack survives propagation and lazy detach of a
     * recursive bind underneath it, including the bind's child mounts. */
    strcpy(user.target,"/slave-d/rec");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/slave-d/rec/local",0755));
    assert(!vfs_path_lookup(ns,root,root,"/slave-source",0,&a));
    assert(!vfs_path_lookup(ns,root,root,"/slave-a/rec",0,&b));
    const uint64_t id=vfs_mount_next_id(),group=vfs_mount_next_peer_id();
    test_fail_heap_after=9;
    assert(vfs_mount_bind_recursive(ns,&a,&b)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(vfs_mount_next_id()==id && vfs_mount_next_peer_id()==group);
    assert(vfs_path_lookup(ns,root,root,"/slave-d/rec/child",0,&found)==-ENOENT);
    vfs_path_put(&a);vfs_path_put(&b);
    strcpy(user.source,"/slave-source");strcpy(user.target,"/slave-a/rec");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND|MS_REC,0));
    const unsigned long long src_child=fixture_shared_id(ns,root,"/slave-source/child");
    const unsigned long long slave_child=fixture_shared_id(ns,root,"/slave-b/rec/child");
    assert(src_child && slave_child && src_child!=slave_child);
    assert(fixture_shared_id(ns,root,"/slave-a/rec/child")==src_child);
    assert(fixture_mount_tag(ns,root,"/slave-b/rec/child"," master:")==src_child);
    assert(fixture_mount_tag(ns,root,"/slave-c/rec/child"," master:")==slave_child);
    assert(fixture_mount_tag(ns,root,"/slave-d/rec/child"," master:")==slave_child);
    assert(!vfs_path_lookup(ns,root,root,"/slave-d/rec/local",0,&b));vfs_path_put(&b);
    assert(vfs_path_lookup(ns,root,root,"/slave-d/rec/child/inside",0,&found)==-ENOENT);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,MNT_DETACH,0,0,0));
    assert(!vfs_path_lookup(ns,root,root,"/slave-d/rec/local",0,&b));vfs_path_put(&b);
    strcpy(user.target,"/slave-d/rec");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    assert(vfs_path_lookup(ns,root,root,"/slave-d/rec/child/inside",0,&found)==-ENOENT);
    while(vfs_reclaim_mounts(32)){}

    /* If only a narrower peer survives, events outside its view can still
     * reach deeper slaves. In-range events use the surviving intermediate group. */
    strcpy(user.source,"/slave-b/narrow");strcpy(user.target,"/slave-peer");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND,0));
    strcpy(user.target,"/slave-b");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_PRIVATE,0));
    assert(!fixture_mount_tag(ns,root,"/slave-b"," master:"));
    assert(fixture_mount_tag(ns,root,"/slave-c"," master:")==middle);
    strcpy(user.target,"/slave-a/narrow/slot");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    const unsigned long long narrowed=fixture_shared_id(ns,root,"/slave-peer/slot");
    assert(narrowed && fixture_mount_tag(ns,root,"/slave-d/narrow/slot"," master:")==narrowed);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    strcpy(user.target,"/slave-a/late");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(fixture_mount_tag(ns,root,"/slave-d/late"," master:")==fixture_shared_id(ns,root,"/slave-a/late"));
    assert(!vfs_kernel_mkdir(ns,"/slave-c/late/forwarded",0755));
    assert(vfs_path_lookup(ns,root,root,"/slave-b/late/forwarded",0,&found)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,root,"/slave-d/late/forwarded",0,&b));vfs_path_put(&b);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    strcpy(user.target,"/slave-peer");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,MNT_DETACH,0,0,0));
    assert(fixture_mount_tag(ns,root,"/slave-c"," master:")==upstream);
    strcpy(user.target,"/slave-a");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,MNT_DETACH,0,0,0));
    assert(!fixture_mount_tag(ns,root,"/slave-c"," master:") && !fixture_mount_tag(ns,root,"/slave-d"," master:"));
    const char *cleanup[]={"/slave-d","/slave-c","/slave-b","/slave-source"};
    for(unsigned i=0;i<sizeof(cleanup)/sizeof(cleanup[0]);++i) {
        strcpy(user.target,cleanup[i]);
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,MNT_DETACH,0,0,0));
    }
    while(vfs_reclaim_mounts(32)){}
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS slave propagation: recursive demotion, directional propagation, covered and lazy detach, bind rollback");
}

/** @brief Relocate a live tree and its propagation receivers in one transaction.
 * @param ns Borrowed fixture namespace. @param root Retained namespace root.
 */
static void runtime_shared_move(struct vfs_namespace *ns,const struct vfs_path *root)
{
    const char *outer[]={"/move-a","/move-b","/move-s","/move-t","/move-src","/move-up"};
    for(unsigned i=0;i<sizeof(outer)/sizeof(outer[0]);++i)assert(!vfs_kernel_mkdir(ns,outer[i],0755));
    struct task actor={.pid=910,.fsuid=1000,.fsgid=1000,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    struct {char source[64],target[64],type[8];} user={"move fixture","/move-a","tmpfs"};
    const uint64_t from=(uintptr_t)user.source,to=(uintptr_t)user.target,type=(uintptr_t)user.type;
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    assert(!vfs_kernel_mkdir(ns,"/move-a/slot",0755));
    assert(!vfs_kernel_mkdir(ns,"/move-a/relocate",0755));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED,0));
    strcpy(user.source,"/move-a");
    for(unsigned i=1;i<=3;++i) {
        strcpy(user.target,outer[i]);
        assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND,0));
        if(i>1)assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SLAVE,0));
    }
    strcpy(user.source,"move fixture");strcpy(user.target,"/move-s/slot");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,0,0));
    struct vfs_path cover={0},original={0},child={0},target={0},found={0};
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&cover));
    strcpy(user.target,"/move-up");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,MS_NODEV,0));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SHARED,0));
    const unsigned long long upstream=fixture_shared_id(ns,root,"/move-up");
    strcpy(user.source,"/move-up");strcpy(user.target,"/move-src");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_BIND,0));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_SLAVE,0));
    assert(!vfs_kernel_mkdir(ns,"/move-src/child",0755));
    strcpy(user.source,"move child");strcpy(user.target,"/move-src/child");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,type,MS_NOSUID,0));
    assert(!vfs_kernel_mkdir(ns,"/move-src/child/data",0755));
    assert(!vfs_path_lookup(ns,root,root,"/move-src",0,&original));
    assert(!vfs_path_lookup(ns,root,root,"/move-src/child",0,&child));
    assert(!vfs_path_lookup(ns,root,root,"/move-a/slot",0,&target));
    const uint64_t id=vfs_path_mount_id(&original),child_id=vfs_path_mount_id(&child);
    const uint64_t next=vfs_mount_next_id(),next_group=vfs_mount_next_peer_id();
    strcpy(user.source,"/move-src");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_UNBINDABLE,0));
    strcpy(user.target,"/move-a/slot");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_MOVE,0)==-EINVAL);
    strcpy(user.target,"/move-src/child");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,0,MS_PRIVATE,0));

    /* Force failure after a receiver tree has been partially prepared. */
    test_fail_heap_after=5;
    assert(vfs_mount_move(ns,&original,&target)==-ENOMEM);
    test_fail_heap_after=-1;
    assert(vfs_mount_next_id()==next && vfs_mount_next_peer_id()==next_group);
    assert(!fixture_shared_id(ns,root,"/move-src") && !fixture_shared_id(ns,root,"/move-src/child"));
    assert(fixture_mount_tag(ns,root,"/move-src"," master:")==upstream);
    assert(!vfs_path_lookup(ns,root,root,"/move-a/slot",0,&found) && vfs_path_equal(&found,&target));
    vfs_path_put(&found);vfs_path_put(&target);
    assert(vfs_path_lookup(ns,root,root,"/move-b/slot/child",0,&found)==-ENOENT);

    strcpy(user.target,"/move-a/slot");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,UINT64_MAX,MS_MOVE,UINT64_MAX));
    assert(vfs_mount_next_id()==next+6 && vfs_mount_next_peer_id()==next_group+2);
    assert(!vfs_path_lookup(ns,root,root,"/move-a/slot",0,&found));
    assert(vfs_path_equal(&found,&original) && vfs_path_mount_id(&found)==id);vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,"/move-a/slot/child",0,&found));
    assert(vfs_path_equal(&found,&child) && vfs_path_mount_id(&found)==child_id);vfs_path_put(&found);
    char name[64];
    assert(!vfs_path_format_link(ns,root,&child,name,sizeof(name)) && !strcmp(name,"/move-a/slot/child"));
    assert(vfs_path_lookup(ns,root,root,"/move-src/child",0,&found)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,root,"/move-b/slot/child",0,&found));
    assert(vfs_path_mount_id(&found)!=child_id && vfs_path_same_inode(&found,&child));
    assert(vfs_path_mount_flags(&found)&MS_NOSUID);vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,"/move-t/slot/child/data",0,&found));vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,"/move-s/slot",0,&found) && vfs_path_equal(&found,&cover));
    vfs_path_put(&found);
    const unsigned long long group=fixture_shared_id(ns,root,"/move-a/slot");
    const unsigned long long child_group=fixture_shared_id(ns,root,"/move-a/slot/child");
    assert(group && child_group && group!=child_group);
    assert(fixture_shared_id(ns,root,"/move-b/slot")==group);
    assert(fixture_shared_id(ns,root,"/move-b/slot/child")==child_group);
    assert(fixture_mount_tag(ns,root,"/move-a/slot"," master:")==upstream);
    assert(fixture_mount_tag(ns,root,"/move-b/slot"," master:")==upstream);
    assert(fixture_mount_tag(ns,root,"/move-t/slot"," master:")==group);
    assert(fixture_mount_tag(ns,root,"/move-t/slot/child"," master:")==child_group);
    strcpy(user.source,"/move-a/slot");strcpy(user.target,"/move-src");
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_MOVE,0)==-EINVAL);
    vfs_path_put(&original);vfs_path_put(&child);
    strcpy(user.target,"/move-a/slot");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,MNT_DETACH,0,0,0));
    assert(vfs_path_lookup(ns,root,root,"/move-b/slot/child",0,&found)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,root,"/move-s/slot",0,&found) && vfs_path_equal(&found,&cover));
    vfs_path_put(&found);vfs_path_put(&cover);
    strcpy(user.target,"/move-s/slot");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    while(vfs_reclaim_mounts(32)){}

    /* The source can itself occupy the receiver slot it is about to vacate. */
    strcpy(user.target,"/move-s/relocate");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,to,type,0,0));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&original));
    strcpy(user.source,user.target);strcpy(user.target,"/move-a/relocate");
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,from,to,0,MS_MOVE,0));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&found) && vfs_path_equal(&found,&original));
    vfs_path_put(&found);
    assert(!vfs_path_lookup(ns,root,root,"/move-s/relocate",0,&found));
    assert(!vfs_path_equal(&found,&original) && vfs_path_same_inode(&found,&original));
    vfs_path_put(&found);vfs_path_put(&original);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    for(unsigned i=sizeof(outer)/sizeof(outer[0]);i--;) {
        if(i==4)continue;
        strcpy(user.target,outer[i]);assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,to,0,0,0,0));
    }
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS shared MS_MOVE: subtree identity, peer/slave replicas, covered slots and atomic failure");
}

/** @brief Verify lazy detach hides a mount tree without revoking retained paths.
 * @param ns Borrowed namespace under fixture execution ownership.
 * @param root Retained namespace anchor. @param fs Base tmpfs for the fixture.
 */
static void runtime_lazy_unmount(struct vfs_namespace *ns,const struct vfs_path *root,
                                 struct tmpfs_super *fs)
{
    const struct reliefos_permissions mode={0755,1000,1000};
    const struct reliefos_permissions file_mode={0644,1000,1000};
    assert(!tmpfs_create(fs,"/lazy-root",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/lazy-link",LINUX_S_IFLNK|0777,"lazy-root",NULL));
    struct vfs_path cover={0},top={0},point={0},child={0},alias={0},result={0};
    assert(!vfs_path_lookup(ns,root,root,"/lazy-root",0,&cover));
    struct vfs_mount *mount=NULL;
    assert(!storage_new_tmpfs_mount("lazy-parent",0,NULL,1000,1000,&mount));
    assert(!vfs_mount_attach(ns,mount,&cover));vfs_mount_put(mount);
    assert(!vfs_path_lookup(ns,root,root,"/lazy-root",0,&top));
    struct storage_volume *outer=vfs_path_context(&top);
    uint32_t outer_id=outer->volume_id;
    assert(!vfs_path_create_node(&top,"child",LINUX_S_IFDIR,&mode,NULL,&point));
    assert(!storage_new_tmpfs_mount("lazy-child",0,NULL,1000,1000,&mount));
    assert(!vfs_mount_attach(ns,mount,&point));vfs_mount_put(mount);
    vfs_path_put(&point);
    assert(!vfs_path_lookup(ns,root,&top,"child",0,&child));
    struct storage_volume *inner=vfs_path_context(&child);
    uint32_t inner_id=inner->volume_id;
    struct vfs_path source={0};
    assert(!vfs_path_create_node(&child,"view",LINUX_S_IFDIR,&mode,NULL,&source));
    assert(!vfs_path_create_node(&child,"alias",LINUX_S_IFDIR,&mode,NULL,&point));
    assert(!vfs_path_new_file(&source,"data",&file_mode,&result));
    uint32_t count=0;
    assert(!vfs_path_write(&result,0,"old",3,&count) && count==3);
    vfs_path_put(&result);
    assert(!vfs_mount_bind(ns,&source,&point));
    vfs_path_put(&source);vfs_path_put(&point);
    assert(!vfs_path_lookup(ns,root,&child,"alias",0,&alias));

    struct task actor={.pid=904,.fsuid=1000,.fsgid=1000};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(&alias,&actor.fs_paths.cwd);
    struct {char target[24],link[24],base[4],file[8],cwd[64];} user={
        .target="/lazy-root",.link="/lazy-link",.base="/",.file="data"};
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    const uint64_t target=(uintptr_t)user.target,link=(uintptr_t)user.link;
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,MNT_DETACH,0,0,0)==-EPERM);
    actor.cap_effective=1ULL<<CAP_SYS_ADMIN;
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,0,0,0,0)==-EBUSY);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,link,MNT_DETACH|UMOUNT_NOFOLLOW,0,0,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,link,MNT_DETACH,0,0,0));
    assert(!actor.lookup_scope.armed && outer->ready && inner->ready);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,MNT_DETACH|MNT_EXPIRE,0,0,0)==-EINVAL);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,(uintptr_t)user.base,MNT_DETACH,0,0,0)==-EBUSY);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_UMOUNT2,target,MNT_DETACH,0,0,0)==-EINVAL);
    assert(!vfs_path_namespace(&top) && !vfs_path_namespace(&child) && !vfs_path_namespace(&alias));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&result) && vfs_path_equal(&result,&cover));
    vfs_path_put(&result);
    assert(vfs_path_lookup(ns,root,root,"/lazy-root/child",0,&result)==-ENOENT);
    assert(!vfs_path_lookup(ns,root,&top,"child",0,&result));
    assert(vfs_path_same_filesystem(&result,&top));vfs_path_put(&result);
    char text[4096];
    assert(!vfs_read_mount_table(ns,root,true,0,text,sizeof(text)-1,&count));text[count]=0;
    assert(!strstr(text,"lazy-root") && !strstr(text,"lazy-child"));
    assert(!vfs_path_lookup(ns,root,&alias,"..",0,&result) && vfs_path_equal(&result,&alias));
    vfs_path_put(&result);
    assert(syscall_directory(ns,&actor,LINUX_SYS_GETCWD,(uintptr_t)user.cwd,sizeof(user.cwd))==(int64_t)sizeof("(unreachable)/"));
    assert(!strcmp(user.cwd,"(unreachable)/"));

    int fd=syscall_open_object(ns,&actor,LINUX_AT_FDCWD,(uintptr_t)user.file,LINUX_O_RDONLY,0);
    assert(fd>=0);
    const struct vfs_path *file=&task_file_for_fd(&actor,fd)->path_ref;
    assert(!vfs_path_read(file,0,text,sizeof(text),&count) && count==3 && !memcmp(text,"old",3));
    assert(!vfs_path_format_link(NULL,NULL,file,text,sizeof(text)) && !strcmp(text,"/data"));
    assert(!vfs_path_rename(ns,file,&alias,"renamed"));
    assert(!vfs_path_link(ns,file,&alias,"hardlink"));
    assert(!vfs_path_remove(ns,file,false));
    assert(!vfs_path_read(file,0,text,sizeof(text),&count) && count==3 && !memcmp(text,"old",3));
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    vfs_path_put(&cover);vfs_path_put(&top);vfs_path_put(&child);vfs_path_put(&alias);
    assert(inner->ready);task_discard_file_fd(&actor,fd);
    assert(outer->ready && inner->ready && vfs_reclaim_pending());
    for(unsigned attempt=0;attempt<3 && vfs_reclaim_pending();++attempt)
        assert(vfs_reclaim_mounts(8));
    assert(!vfs_reclaim_pending());
    assert(!storage_mounted_volume(outer_id) && !storage_mounted_volume(inner_id));
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS lazy unmount: immediate subtree removal, held paths, mount-root boundary and deferred cleanup");
}

/** @brief Exercise per-attachment bind remount and canonical OFD writer lifetime.
 * @param ns Borrowed test namespace with both source and destination visible.
 * @param root Held namespace root. @param fs Base tmpfs for fixture mountpoints.
 */
static void runtime_bind_remount(struct vfs_namespace *ns,const struct vfs_path *root,
                                 struct tmpfs_super *fs)
{
    struct {
        char source[32],target[32],source_file[40],target_file[40];
    } user={"/bind-remount-source","/bind-remount-target",
        "/bind-remount-source/data","/bind-remount-target/data"};
    assert(!tmpfs_create(fs,user.source,LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,user.target,LINUX_S_IFDIR|0755,NULL,NULL));
    struct task actor={.pid=905,.fsuid=1000,.fsgid=1000,.cap_effective=1ULL<<CAP_SYS_ADMIN};
    sched_task_limits(&actor)->nofile.rlim_cur=32;
    vfs_path_get(root,&actor.fs_paths.root);vfs_path_get(root,&actor.fs_paths.cwd);
    lookup_user_base=(uintptr_t)&user;lookup_user_bytes=sizeof(user);
    uint64_t source=(uintptr_t)user.source,target=(uintptr_t)user.target;
    const uint64_t remount=MS_BIND|MS_REMOUNT;
    struct vfs_path point={0},original={0},bound={0},child={0};
    struct vfs_mount *mount=NULL;
    assert(!vfs_path_lookup(ns,root,root,user.source,0,&point));
    assert(!storage_new_tmpfs_mount("bind-fixture",MS_NOATIME,"size=32768",1000,1000,&mount));
    assert(!vfs_mount_attach(ns,mount,&point));vfs_mount_put(mount);vfs_path_put(&point);
    assert(!vfs_path_lookup(ns,root,root,user.source,0,&original));
    struct reliefos_permissions mode={0600,1000,1000};
    assert(!vfs_path_new_file(&original,"data",&mode,&point));vfs_path_put(&point);
    mode.mode=0755;
    assert(!vfs_path_create_node(&original,"child",LINUX_S_IFDIR,&mode,NULL,&point));
    assert(!storage_new_tmpfs_mount("bind-child",MS_RELATIME,NULL,1000,1000,&mount));
    assert(!vfs_mount_attach(ns,mount,&point));vfs_mount_put(mount);vfs_path_put(&point);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,source,target,UINT64_MAX,MS_BIND|MS_REC,UINT64_MAX));
    assert(!vfs_path_lookup(ns,root,root,user.target,0,&bound));
    assert(!vfs_path_lookup(ns,root,&bound,"child",0,&child));

    int source_fd=syscall_open_object(ns,&actor,LINUX_AT_FDCWD,(uintptr_t)user.source_file,LINUX_O_RDWR,0);
    int path_fd=syscall_open_object(ns,&actor,LINUX_AT_FDCWD,(uintptr_t)user.target_file,LINUX_O_PATH,0);
    assert(source_fd>=0 && path_fd>=0);
    const uint64_t policy=MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC;
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,UINT64_MAX,target,UINT64_MAX,
                             remount|policy|MS_SYNCHRONOUS|MS_REC,UINT64_MAX));
    assert(vfs_path_mount_flags(&bound)==(policy|MS_NOATIME));
    assert(vfs_path_mount_flags(&original)==MS_NOATIME && vfs_path_mount_flags(&child)==MS_RELATIME);
    struct linux_statfs_abi stats;
    assert(!vfs_path_statfs(&bound,&stats) && stats.f_blocks==8 &&
        (stats.f_flags&~LINUX_ST_VALID)==(policy|MS_NOATIME));
    char table[4096];uint32_t count=0;
    assert(!vfs_read_mount_table(ns,root,true,0,table,sizeof(table)-1,&count));table[count]=0;
    assert(strstr(table," /bind-remount-target ro,nosuid,nodev,noexec,noatime - tmpfs bind-fixture rw\n"));
    struct task_file *origin=task_file_for_fd(&actor,source_fd);
    assert(!vfs_path_write(&origin->path_ref,0,"x",1,&count) && count==1);
    assert(syscall_open_object(ns,&actor,LINUX_AT_FDCWD,(uintptr_t)user.target_file,LINUX_O_WRONLY,0)==-EROFS);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,(uintptr_t)user.target_file,0,remount,0)==-EINVAL);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,target,0,remount|MS_NODIRATIME,0));
    assert(vfs_path_mount_flags(&bound)==(MS_NODIRATIME|MS_RELATIME));

    int fd=syscall_open_object(ns,&actor,LINUX_AT_FDCWD,(uintptr_t)user.target_file,LINUX_O_RDWR,0);
    assert(fd>=0 && !task_file_for_fd(&actor,fd)->provider_file);
    int duplicate=task_duplicate_file_fd(&actor,fd,0,0);
    assert(duplicate>=0 && duplicate!=fd);
    /* A mapping retains the canonical OFD with the same get/put pair. */
    struct task_file *mapping_pin=task_file_get(task_file_for_fd(&actor,duplicate));assert(mapping_pin);
    task_discard_file_fd(&actor,fd);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,target,0,remount|policy,0)==-EBUSY);
    task_discard_file_fd(&actor,duplicate);
    assert(scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,target,0,remount|policy,0)==-EBUSY);
    assert(vfs_path_mount_flags(&bound)==(MS_NODIRATIME|MS_RELATIME));
    task_file_put(mapping_pin);
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,target,0,remount|policy|MS_STRICTATIME,0));
    assert(vfs_path_mount_flags(&bound)==policy);
    task_discard_file_fd(&actor,source_fd);task_discard_file_fd(&actor,path_fd);

    assert(!vfs_path_remount(&original,MS_RDONLY));
    assert(!scoped_mount_call(ns,&actor,LINUX_SYS_MOUNT,0,target,0,remount,0));
    assert(vfs_path_mount_flags(&bound)==MS_RDONLY && vfs_path_mount_flags(&child)==MS_RELATIME);
    assert(!vfs_path_remount(&original,0));
    assert(!(vfs_path_mount_flags(&bound)&MS_RDONLY));
    assert(!vfs_mount_unmount(ns,&child));vfs_path_put(&child);
    assert(!vfs_mount_unmount(ns,&bound));vfs_path_put(&bound);
    assert(!vfs_path_lookup(ns,root,&original,"child",0,&child));
    assert(!vfs_mount_unmount(ns,&child));vfs_path_put(&child);
    assert(!vfs_mount_unmount(ns,&original));vfs_path_put(&original);
    vfs_path_put(&actor.fs_paths.root);vfs_path_put(&actor.fs_paths.cwd);
    lookup_user_base=lookup_user_bytes=0;
    puts("PASS bind remount: local policy, shared readonly, and stateless writer until final OFD put");
}

/** @brief Resolve pending scripts and their interpreters in a noninitial task graph.
 * @param fs Borrowed memory filesystem with no global namespace published.
 * Uses actual namei/inodes/script parser, tests final DAC, and retires every
 * task argument and path on success or allocation failure.
 */
static void pending_script_launch(struct tmpfs_super *fs)
{
    struct vfs_namespace graph={0},*ns=&graph;
    struct vfs_mount *base=NULL;
    assert(!vfs_system_namespace());
    assert(!initial_volume(&g_volumes[0],&base));
    assert(!vfs_namespace_init(ns,base));vfs_mount_put(base);
    struct vfs_path root={0},script={0},interpreter={0};
    assert(!vfs_namespace_root(ns,&root));
    struct reliefos_permissions mode={0755,1000,1000};
    assert(!vfs_path_create_node(&root,"init-script",LINUX_S_IFREG,&mode,NULL,&script));
    assert(!vfs_path_create_node(&root,"script-interpreter",LINUX_S_IFREG,&mode,NULL,&interpreter));
    const char text[]="#!/script-interpreter --flag words\n";uint32_t written;
    assert(!vfs_path_write(&script,0,text,sizeof(text)-1,&written) && written==sizeof(text)-1);
    assert(!vfs_path_write(&interpreter,0,"\177ELF",4,&written) && written==4);
    bool oom_complete=false;
    for(int scenario=-2;scenario<100;++scenario) {
        static struct task actor;actor=(struct task){.pid=1901,.fsuid=1000,.fsgid=1000,.flags=TASK_FLAG_PENDING_LOAD};
        assert(!sched_task_fs_start(&actor,ns));
        vfs_path_get(&script,&sched_task_mm(&actor)->executable_path);
        const char data[]="/init-script\0tail\0A=one two";
        actor.exec_data=kernel_malloc(sizeof(data));assert(actor.exec_data);memcpy(actor.exec_data,data,sizeof(data));
        actor.exec_data_len=sizeof(data);actor.exec_argc=2;actor.exec_envc=1;
        actor.exec_argv=kernel_malloc(3*sizeof(char *));actor.exec_envp=kernel_malloc(2*sizeof(char *));
        assert(actor.exec_argv && actor.exec_envp);
        actor.exec_argv[0]=actor.exec_data;actor.exec_argv[1]=actor.exec_data+13;actor.exec_argv[2]=NULL;
        actor.exec_envp[0]=actor.exec_data+18;actor.exec_envp[1]=NULL;
        /* A prebound kernel path does not override the task's final execution
         * authority, for the script or its eventual interpreter. */
        mode.mode=scenario==-2 ? 0600 : 0755;assert(!vfs_path_permissions(&script,&mode,true));
        struct reliefos_permissions executable={0700,scenario==-1 ? 2000 : 1000,1000};
        assert(!vfs_path_permissions(&interpreter,&executable,true));
        if(scenario>=0)test_fail_heap_after=scenario;
        int rc=userland_resolve_pending_scripts(&actor,"/init-script");test_fail_heap_after=-1;
        assert(actor.exec_argv && actor.exec_envp && actor.exec_data);
        if(scenario<0)assert(rc==-EACCES);
        else if(rc)assert(rc==-ENOMEM);
        else {
            assert(actor.exec_argc==4 && actor.exec_envc==1);
            assert(!strcmp(actor.exec_argv[0],"/script-interpreter") && !strcmp(actor.exec_argv[1],"--flag words"));
            assert(!strcmp(actor.exec_argv[2],"/init-script") && !strcmp(actor.exec_argv[3],"tail"));
            assert(!strcmp(actor.exec_envp[0],"A=one two"));
            assert(vfs_path_same_inode(&sched_task_mm(&actor)->executable_path,&interpreter));
            oom_complete=true;
        }
        kernel_free(actor.exec_argv);kernel_free(actor.exec_envp);kernel_free(actor.exec_data);
        vfs_path_put(&sched_task_mm(&actor)->executable_path);sched_task_fs_release(&actor);
        if(oom_complete)break;
    }
    assert(oom_complete);
    assert(!vfs_path_remove(ns,&script,false) && !vfs_path_remove(ns,&interpreter,false));
    vfs_path_put(&script);vfs_path_put(&interpreter);vfs_path_put(&root);assert(!vfs_namespace_destroy(ns));
    struct storage_node missing;assert(tmpfs_lookup(fs,"/init-script",&missing)==-ENOENT);
    puts("PASS pending /init scripts share execve parsing, one optional argument, final script/interpreter DAC and complete OOM ownership");
}

static struct vfs_namespace *namespace_handle_target;

/** @brief Model a proc magic link and its searchable parent directory. */
static int namespace_handle_lookup(const char *name, struct storage_node *node)
{
    bool root = !strcmp(name, "/handles");
    if (!root && strcmp(name, "/handles/mnt") && strcmp(name, "/handles/user")) return -ENOENT;
    *node = (struct storage_node){.type = root ? RELIEFOS_FS_TYPE_DIR : RELIEFOS_FS_TYPE_SYMLINK,
        .flags = STORAGE_NODE_FLAG_PROC | (root ? 0 : STORAGE_NODE_FLAG_MAGIC_LINK)};
    return 0;
}

/** @brief Resolve the fixture magic link to a real anonymous nsfs inode. */
static int namespace_handle_follow(const char *name, struct vfs_path *out)
{
    if (!strcmp(name, "/handles/user")) return nsfs_create_user_path(NULL, out);
    assert(!strcmp(name, "/handles/mnt"));
    return nsfs_create_path(namespace_handle_target, out);
}

/** @brief Open a retained nsfs handle through real pathname, DAC and FD logic. */
static void runtime_namespace_handle_open(struct vfs_namespace *ns, const struct vfs_path *root,
                                          bool user)
{
    static const struct vfs_pseudo_provider provider = {
        .root = "/handles", .lookup = namespace_handle_lookup, .follow = namespace_handle_follow,
        .permissions = fs_virtual_permissions};
    struct reliefos_permissions mode = {0755, 1000, 1000};
    struct vfs_path point = {0}, top = {0};
    struct vfs_mount *mount = NULL;
    assert(!vfs_path_create_node(root, "namespace-handles", LINUX_S_IFDIR, &mode, NULL, &point));
    assert(!vfs_pseudo_mount_new(&provider, &mount));
    assert(!vfs_mount_attach(ns, mount, &point));
    vfs_mount_put(mount);
    assert(!vfs_path_lookup(ns, root, root, "/namespace-handles", VFS_LOOKUP_FOLLOW, &top));
    assert(top.mount == mount);

    struct task actor = {.pid = 905, .fsuid = 1000, .fsgid = 1000};
    sched_task_limits(&actor)->nofile.rlim_cur = 32;
    vfs_path_get(root, &actor.fs_paths.root);
    vfs_path_get(root, &actor.fs_paths.cwd);
    char name[32];
    strcpy(name, user ? "/namespace-handles/user" : "/namespace-handles/mnt");
    lookup_user_base = (uintptr_t)name;
    lookup_user_bytes = sizeof(name);
    namespace_handle_target = ns;
    unsigned refs = ns->references;
    int fd = syscall_open_object(ns, &actor, LINUX_AT_FDCWD, (uintptr_t)name, LINUX_O_RDONLY | LINUX_O_CLOEXEC, 0);
    int pathfd = syscall_open_object(ns, &actor, LINUX_AT_FDCWD, (uintptr_t)name,
                                     LINUX_O_PATH | LINUX_O_RDWR | LINUX_O_TRUNC, 0);
    assert(fd >= 0 && pathfd >= 0 && fd != pathfd);
    struct task_file *handle = task_file_for_fd(&actor, fd);
    assert(nsfs_path_namespace(&handle->path_ref) == (user ? NULL : ns));
    assert(nsfs_path_namespace(&task_file_for_fd(&actor, pathfd)->path_ref) == (user ? NULL : ns));
    assert(nsfs_path_type(&handle->path_ref) == (user ? CLONE_NEWUSER : CLONE_NEWNS));
    struct user_namespace *scope = (void *)1;
    assert(nsfs_path_user_namespace(&handle->path_ref, &scope) == user && !scope);
    assert(task_fd_descriptor_flags(&actor, fd) == RELIEFOS_FD_CLOEXEC);
    assert(task_file_for_fd(&actor, pathfd)->flags & TASK_FILE_FLAG_PATH);

    const uint64_t reads[] = {LINUX_SYS_READ, LINUX_SYS_PREAD64, LINUX_SYS_READV, LINUX_SYS_PREADV, LINUX_SYS_PREADV2};
    const uint64_t writes[] = {LINUX_SYS_WRITE, LINUX_SYS_PWRITE64, LINUX_SYS_WRITEV, LINUX_SYS_PWRITEV, LINUX_SYS_PWRITEV2};
    assert(!cgroup_tasks[0]);
    cgroup_tasks[0] = &actor;
    for (unsigned i = 0; i < sizeof(reads) / sizeof(reads[0]); ++i) {
        assert(syscall_legacy_io(reads[i], fd, 0, 0, 0, 0, 0) == -EINVAL);
        assert(syscall_legacy_io(reads[i], pathfd, 0, 0, 0, 0, 0) == -EBADF);
        assert(syscall_legacy_io(writes[i], fd, 0, 0, 0, 0, 0) == -EBADF);
        assert(syscall_legacy_io(writes[i], pathfd, 0, 0, 0, 0, 0) == -EBADF);
    }
    actor.syscall_fd = fd;
    actor.syscall_file = handle;
    actor.syscall_file_number = LINUX_SYS_LSEEK;
    assert(syscall_legacy_io(LINUX_SYS_LSEEK, fd, 0, RELIEFOS_SEEK_SET, 0, 0, 0) == -ESPIPE);
    assert(syscall_legacy_io(LINUX_SYS_LSEEK, fd, 0, 6, 0, 0, 0) == -EINVAL);
    assert(!handle->offset && !handle->io_owner);
    actor.syscall_file = NULL;
    assert(syscall_legacy_io(LINUX_SYS_LSEEK, pathfd, 0, RELIEFOS_SEEK_SET, 0, 0, 0) == -EBADF);
    cgroup_tasks[0] = NULL;

    int64_t result = 0;
    assert(syscall_ioctl_front(&actor, fd, NS_GET_NSTYPE, UINT64_MAX, &result) &&
           result == (user ? CLONE_NEWUSER : CLONE_NEWNS));
    assert(syscall_ioctl_front(&actor, fd, NSIO << 8 | 0xff, 0, &result) && result == -ENOTTY);
    assert(syscall_ioctl_front(&actor, fd, FIONREAD, UINT64_MAX, &result) && result == -EFAULT);
    int32_t value = 1;
    lookup_user_base = (uintptr_t)&value;
    lookup_user_bytes = sizeof(value);
    assert(syscall_ioctl_front(&actor, fd, FIONBIO, (uintptr_t)&value, &result) && !result);
    assert(handle->flags & LINUX_O_NONBLOCK);
    assert(syscall_ioctl_front(&actor, fd, FIONREAD, (uintptr_t)&value, &result) && !result && !value);
    assert(syscall_ioctl_front(&actor, fd, FIONCLEX, UINT64_MAX, &result) && !result);
    assert(!task_fd_descriptor_flags(&actor, fd));
    assert(syscall_ioctl_front(&actor, pathfd, NS_GET_NSTYPE, 0, &result) && result == -EBADF);

    lookup_user_base = (uintptr_t)name;
    lookup_user_bytes = sizeof(name);
    const uint32_t denied[] = {LINUX_O_WRONLY, LINUX_O_RDWR, LINUX_O_RDONLY | LINUX_O_TRUNC};
    unsigned opened_refs = ns->references;
    for (unsigned i = 0; i < sizeof(denied) / sizeof(denied[0]); ++i)
        assert(syscall_open_object(ns, &actor, LINUX_AT_FDCWD, (uintptr_t)name, denied[i], 0) == -EPERM);
    assert(ns->references == opened_refs);
    task_discard_file_fd(&actor, pathfd);
    task_discard_file_fd(&actor, fd);
    assert(ns->references == refs);

    namespace_handle_target = NULL;
    lookup_user_base = lookup_user_bytes = 0;
    sched_task_fs_release(&actor);
    assert(!vfs_mount_unmount(ns, &top));
    vfs_path_put(&top);
    assert(!vfs_path_remove(ns, &point, true));
    vfs_path_put(&point);
    puts(user ? "PASS user nsfs descriptors: open, I/O, seek, ioctl and initial scope"
              : "PASS mount nsfs descriptors: open, I/O, seek, ioctl and graph release");
}

int main(int argc,char **argv)
{
    storage_fixture_register_filesystems();
    struct module unavailable={0};
    struct storage_volume closed={.ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS};
    struct vfs_mount *closed_mount=NULL;
    /* An unavailable provider must be rejected before its root callback is
     * entered. The absent backing returns EINVAL if consulted prematurely. */
    assert(storage_create_vfs_mount(&closed,&unavailable,&closed_mount)==-ENODEV);
    assert(!closed_mount);
    struct tmpfs_super *fs=NULL,*second=NULL;
    assert(!tmpfs_new(0,0,"size=0,nr_inodes=0",1000,1000,&fs));
    assert(!tmpfs_new(2,0,"size=0,nr_inodes=0",1000,1000,&second));
    g_volumes[0]=(struct storage_volume){.volume_id=0,.kind=STORAGE_VOLUME_ANONYMOUS,.ready=true,
        .filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,.tmpfs=fs};
    g_volumes[2]=(struct storage_volume){.volume_id=2,.kind=STORAGE_VOLUME_ANONYMOUS,.ready=true,
        .filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,.tmpfs=second};
    pending_script_launch(fs);
    real_instance_dispatch(&g_volumes[0]);
    g_active_volume=&g_volumes[0];
    assert(!tmpfs_create(fs,"/mnt",LINUX_S_IFDIR|0755,NULL,NULL));
    assert(!tmpfs_create(fs,"/mnt/old",LINUX_S_IFREG|0644,NULL,NULL));
    assert(!tmpfs_create(second,"/new",LINUX_S_IFREG|0644,NULL,NULL));
    assert(!tmpfs_create(second,"/link",LINUX_S_IFLNK|0777,"new",NULL));
    assert(!tmpfs_create(second,"/dangling",LINUX_S_IFLNK|0777,"future",NULL));
    struct vfs_namespace ns={0};struct vfs_mount *mount=NULL;
    assert(!storage_create_vfs_mount(&g_volumes[0],NULL,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    struct vfs_path root={0},old_dir={0},old_file={0},top={0},file={0};
    assert(!vfs_namespace_root(&ns,&root));
    runtime_namespace_handle_open(&ns, &root, false);
    runtime_namespace_handle_open(&ns, &root, true);
    real_mount_description(&ns,&root,"tmpfs","rw");
    /* A registered storage codec without the audited epoch capability must
     * remain live even when it uses the common native VFS adapter. */
    const struct storage_filesystem_ops *audited=g_volumes[0].fs_ops;
    struct storage_filesystem_ops dynamic=*audited;dynamic.flags&=~STORAGE_FS_LOOKUP_EPOCH;
    g_volumes[0].fs_ops=&dynamic;
    assert(!root.mount->ops->lookup_generation(root.mount->context));
    struct vfs_path dynamic_file={0};
    assert(vfs_path_lookup_child(&root,"dynamic-codec",&dynamic_file)==-ENOENT);
    assert(!tmpfs_create(fs,"/dynamic-codec",LINUX_S_IFREG|0644,NULL,NULL));
    assert(!vfs_path_lookup_child(&root,"dynamic-codec",&dynamic_file));vfs_path_put(&dynamic_file);
    assert(!tmpfs_unlink(fs,"/dynamic-codec",false));g_volumes[0].fs_ops=audited;
    assert(root.mount->ops->lookup_generation(root.mount->context));
    runtime_tmpfs_capacity();
    runtime_mount_objects(&ns,&root,fs);
    runtime_failed_teardown();
    runtime_detached_mount(&ns,&root);
    runtime_new_mount_api(&ns,&root,fs);
    runtime_proc_mount_api(&ns,&root,fs);
    runtime_sysfs_mount_api(&ns,&root,fs);
    runtime_attachment_policies(&ns,&root);
    runtime_mount_syscalls(&ns,&root,fs);
    runtime_retained_dirfd(&ns,&root,fs);
    runtime_mount_user_authority(&ns,&root,fs);
    runtime_mount_user_backends(&ns,&root,fs);
    runtime_file_bind(&ns,&root,fs);
    runtime_recursive_bind(&ns,&root,fs);
    runtime_shared_mounts(&ns,&root);
    runtime_slave_mounts(&ns,&root);
    runtime_shared_move(&ns,&root);
    runtime_bind_remount(&ns,&root,fs);
    runtime_lazy_unmount(&ns,&root,fs);
    device_mount_objects(&ns,&root,fs);
    assert(!vfs_path_lookup(&ns,&root,&root,"mnt",VFS_LOOKUP_FOLLOW,&old_dir));
    assert(!vfs_path_lookup(&ns,&root,&old_dir,"old",VFS_LOOKUP_FOLLOW,&old_file));
    char long_target[512],long_readback[512];
    for(unsigned i=0;i<200;++i){long_target[2*i]='.';long_target[2*i+1]='/';}
    strcpy(long_target+400,"mnt/old");
    struct reliefos_permissions link_mode={0777,1000,1000};struct vfs_path long_link={0},followed={0};
    assert(!vfs_path_create_node(&root,"long-link",LINUX_S_IFLNK,&link_mode,long_target,&long_link));
    size_t link_length=0;
    assert(!vfs_path_readlink(&long_link,long_readback,sizeof(long_readback),&link_length) &&
        link_length==strlen(long_target) && !memcmp(long_target,long_readback,link_length));
    assert(!vfs_path_lookup(&ns,&root,&root,"long-link",VFS_LOOKUP_FOLLOW,&followed));
    assert(vfs_path_same_inode(&followed,&old_file));vfs_path_put(&followed);
    assert(!vfs_path_remove(&ns,&long_link,false));vfs_path_put(&long_link);
    held_permissions(&ns,&root,fs,&old_file,&old_dir);
    struct storage_node held=*vfs_path_node(&old_file);
    uint32_t written=0;
    assert(!tmpfs_write(fs,held.first_cluster,0,"old inode",9,&written) && written==9);
    writer_leases(&held);
    assert(storage_inode_volume_busy(0));
    /* Lookups use the directory inode pinned in each dentry and cross the
     * real graph edge; the native volume contains no namespace pathname. */
    assert(!storage_create_vfs_mount(&g_volumes[2],NULL,&mount));
    assert(!vfs_mount_attach(&ns,mount,&old_dir));vfs_mount_put(mount);
    assert(!vfs_path_lookup(&ns,&root,&root,"/mnt/link",VFS_LOOKUP_FOLLOW,&file));
    assert(vfs_path_node(&file)->volume_id==2 && vfs_path_node(&file)->type==RELIEFOS_FS_TYPE_FILE);
    vfs_path_put(&file);
    assert(!vfs_path_lookup(&ns,&root,&root,"/mnt",VFS_LOOKUP_FOLLOW,&top));
    held_task_paths(&ns,&root,&old_dir,&old_file);
    create_held_file(&old_dir,false);
    create_held_file(&top,true);
    char retained[16]={0};uint32_t read=0;
    assert(!vfs_path_read(&old_file,0,retained,sizeof(retained),&read) && read==9 && !memcmp(retained,"old inode",9));
    uint64_t cursor=0;struct reliefos_dir_entry entry;bool found_new=false;int step;
    while((step=vfs_path_readdir(&top,&cursor,&entry))>0) {
        if(!strcmp(entry.name,"new"))found_new=true;
        assert(strcmp(entry.name,"old"));
    }
    assert(!step && found_new);
    assert(!vfs_path_lookup(&ns,&root,&old_dir,"old",VFS_LOOKUP_FOLLOW,&file));
    assert(vfs_path_node(&file)->volume_id==0 && vfs_path_equal(&file,&old_file));vfs_path_put(&file);
    assert(!tmpfs_unlink(fs,"/mnt/old",false));
    assert(!tmpfs_unlink(fs,"/mnt/direct-new",false));
    memset(retained,0,sizeof(retained));
    assert(!vfs_path_read(&old_file,0,retained,sizeof(retained),&read) && read==9 && !memcmp(retained,"old inode",9));
    assert(!tmpfs_stat(fs,held.first_cluster,&(struct linux_stat_abi){0}));
    assert(!tmpfs_unlink(fs,"/mnt",true));
    vfs_path_unlinked(&old_dir);
    char removed_cwd[VFS_PATH_MAX];
    assert(vfs_path_getcwd(&ns,&root,&old_dir,removed_cwd,sizeof(removed_cwd))==-ENOENT);
    assert(vfs_path_getcwd(&ns,&old_dir,&old_dir,removed_cwd,sizeof(removed_cwd))==-ENOENT);
    /* A held removed directory is still a valid object for . and .. . */
    assert(!vfs_path_lookup(&ns,&root,&old_dir,".",VFS_LOOKUP_FOLLOW,&file));
    assert(vfs_path_equal(&file,&old_dir));vfs_path_put(&file);
    assert(!vfs_mount_unmount(&ns,&top));vfs_path_put(&top);
    vfs_path_put(&old_file);
    assert(tmpfs_stat(fs,held.first_cluster,&(struct linux_stat_abi){0})==-2);
    vfs_path_put(&old_dir);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns));
    assert(!storage_inode_volume_busy(0) && !storage_inode_volume_busy(2));
    assert(!tmpfs_create(fs,"/mnt",LINUX_S_IFDIR|0755,NULL,NULL));
    initial_managed_rollback();
    initial_namespace();
    production_initial_namespace(fs);
    tmpfs_destroy(fs);tmpfs_destroy(second);
    g_volumes[0]=(struct storage_volume){0};g_volumes[2]=(struct storage_volume){0};
    if(argc==3)ext_family(argv[1],argv[2]);
    if(argc==2)iso_filesystem(argv[1]);
    if(argc==4)cluster_filesystem(argv[1],argv[2],!strcmp(argv[3],"exfat"));
    /* The boot device backing survives namespace teardown. Further mounts
     * exercise the same retained filesystem through the ordinary syscall. */
    assert(!tmpfs_new(0,0,"size=0,nr_inodes=0",0,0,&fs));
    g_volumes[0]=(struct storage_volume){.volume_id=0,.kind=STORAGE_VOLUME_ANONYMOUS,
        .ready=true,.filesystem=STORAGE_FILESYSTEM_TMPFS,.fs_ops=&storage_tmpfs_ops,.tmpfs=fs};
    ns=(struct vfs_namespace){0};
    assert(!storage_create_vfs_mount(&g_volumes[0],NULL,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));
    cgroup_mount_syscalls(&ns,&root);
    devtmpfs_mount_syscalls(&ns,&root,fs);
    devpts_mount_syscalls(&ns,&root,fs);
    vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && !storage_inode_volume_busy(0));
    tmpfs_destroy(fs);g_volumes[0]=(struct storage_volume){0};
    puts("PASS real tmpfs mount backend: inode-relative lookup, covered cwd, symlink traversal, removed objects retained through final path, no text-prefix routing");
    return 0;
}
