#include "block_description_fixture.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sound/asound.h>
#include <linux/soundcard.h>
#include <linux/poll.h>
#include <reliefnt/sched.h>
#include <reliefnt/time.h>
#include <reliefnt/wait.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/random.h>
#include <reliefnt/signal.h>
#include <reliefnt/fsnotify.h>
#include "../../fs/fs_internal.h"
#include <reliefnt/devfs.h>
/** @brief Keep device discovery outside this descriptor-table fixture.
 * @param type Requested native character/block type.
 * @param device Unmodelled Linux device number. @param out Unused output.
 * @return ENXIO. Actual discovery/rdev/open are covered by devfs_rdev and the
 * owned native initramfs probe; this scalar descriptor fixture has no devices.
 */
int devfs_lookup_rdev(uint32_t type,uint64_t device,struct storage_node *out)
{assert(type==LINUX_S_IFCHR || type==LINUX_S_IFBLK);(void)device;(void)out;return -6;}
static struct storage_inode_ref descriptor_inode;
static unsigned descriptor_truncates;
static int descriptor_truncate_error,descriptor_inode_get_error;
static bool descriptor_pty_permissions_enabled;
static struct reliefos_permissions descriptor_pty_permissions;

static struct task *descriptor_dispatch_task;
static unsigned transfer_pipe_mode,transfer_pipe_calls,transfer_pipe_bytes;
static unsigned char transfer_pipe_data[16];
static struct kernel_wait_queue transfer_pipe_waiters={.lock=KERNEL_SPINLOCK_INIT};
static unsigned descriptor_dispatch_sleep_count;
static unsigned descriptor_swap_wait_stage;
static unsigned descriptor_stage_references;
static bool descriptor_require_stage_drain, descriptor_stage_drained;
static unsigned descriptor_module_retry_stage;
static struct task_file *descriptor_module_source;
static unsigned descriptor_mmap_retry_stage;
static struct task_file *descriptor_mmap_source;
static bool descriptor_mm_final_test;
static unsigned descriptor_mm_dispatch_calls;
static bool descriptor_dirent_io_pending;
static int descriptor_module_prepare_error;
static bool descriptor_module_check_selection;
static struct task *descriptor_dispatch_current(void)
{ return descriptor_dispatch_task; }
static uint32_t descriptor_dispatch_pid(void)
{ return descriptor_dispatch_task ? descriptor_dispatch_task->pid : 0; }
static void descriptor_dispatch_sleep(uint64_t deadline)
{
    ++descriptor_dispatch_sleep_count;
    if (descriptor_swap_wait_stage) {
        assert(descriptor_dispatch_task && deadline == time_ticks() + 1u);
        descriptor_dispatch_task->state = TASK_BLOCKED;
        descriptor_dispatch_task->wake_tick = deadline;
    }
}
static int64_t descriptor_dispatch_regs(struct task *task, uint64_t number,
                                        uint64_t a0, uint64_t a1, uint64_t a2,
                                        uint64_t a3, uint64_t a4, uint64_t a5);
static int64_t descriptor_dispatch_clone(const struct trap_frame *frame,
                                         uint64_t flags, uint64_t stack,
                                         uint64_t parent_tid, uint64_t child_tid,
                                         uint64_t tls);
static int64_t descriptor_dispatch_fork(const struct trap_frame *frame);
static int64_t descriptor_dispatch_vfork(const struct trap_frame *frame);

#define sched_current_task descriptor_dispatch_current
#define sched_current_pid descriptor_dispatch_pid
#define sched_sleep_current_until descriptor_dispatch_sleep
#define sched_clone_current descriptor_dispatch_clone
#define syscall_clone_prepared descriptor_dispatch_clone
#define sched_fork_current descriptor_dispatch_fork
#define sched_vfork_current descriptor_dispatch_vfork
#define RELIEFOS_SYSCALL_FRAME_DISPATCH descriptor_dispatch_regs
#include "../../block/core/storage_wait.c"
#include "modules/syscall_dispatch.h"
#undef RELIEFOS_SYSCALL_FRAME_DISPATCH
#undef sched_vfork_current
#undef sched_fork_current
#undef sched_clone_current
#undef syscall_clone_prepared
#undef sched_current_task
#undef sched_current_pid
#undef sched_sleep_current_until

/* Real DRM operation-table dispatch below; hardware/backend state is modelled. */
void drm_file_close(struct task_file *file)
{ if (file) file->drm_file = NULL; }
void drm_prime_file_close(struct task_file *file) { (void)file; }
/** @brief Require the descriptor fixture to close only card/PRIME files.
 * @param file Borrowed closing description, with no modeled sync fences. */
void drm_sync_close(struct task_file *file)
{ assert(file->kind != TASK_FILE_KIND_DRM_SYNC); }
/* This fixture models only file operations, not device discovery/publication.
 * Real service admission/DRM publication is linked by drm_core_test and covered
 * by the native DRM coordinator; no broker implementation is stubbed here. */
int drm_core_services_start(void) { return 0; }
void drm_core_services_stop(void) {}

static unsigned descriptor_drm_read_count;
int drm_file_read(struct task *task, struct task_file *file,
                  void *buffer, uint32_t length)
{
    assert(task == descriptor_dispatch_task && file && file->drm_file);
    assert(buffer && length == 1);
    ++descriptor_drm_read_count;
    return (file->flags & RELIEFOS_O_NONBLOCK) ? -RELIEFOS_EAGAIN
                                                : KERNEL_SYSCALL_BLOCKED;
}
int64_t drm_file_ioctl(struct task *task, struct task_file *file,
                       uint32_t command, uint64_t argument)
{ (void)task; (void)file; (void)command; (void)argument; abort(); }
uint32_t drm_file_poll(struct task_file *file, uint32_t events)
{ (void)file; (void)events; abort(); }


int64_t syscall_clone3(const struct trap_frame *frame, uint64_t arguments,
                       uint64_t size)
{ (void)frame; (void)arguments; (void)size; abort(); }
int64_t kernel_signal_rt_sigreturn(struct task *task, struct trap_frame *frame)
{ (void)task; (void)frame; abort(); }
void net_close_owner_sockets(uint32_t owner_pid) { (void)owner_pid; }
void net_tcp_maintenance(void) { }
/* Permission/descriptor preflight is tested with the real module syscalls
 * separately; this frame fixture injects its result before any OFD promotion. */
int syscall_module_file_prepare(uint64_t fd,uint64_t flags)
{
    (void)flags;
    if(descriptor_module_check_selection) {
        struct task_file *file=task_file_for_io(descriptor_dispatch_task,(int)fd);
        return file && file->node.first_cluster==0x5678 ? 0 : -RELIEFOS_EBADF;
    }
    return descriptor_module_prepare_error;
}

static int64_t descriptor_dispatch_regs(struct task *task, uint64_t number,
                                        uint64_t a0, uint64_t a1, uint64_t a2,
                                        uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    if (descriptor_swap_wait_stage) {
        assert(number == LINUX_SYS_READ || number == LINUX_SYS_READV || number == LINUX_SYS_MLOCK);
        return descriptor_swap_wait_stage++ == 1 ? KERNEL_SYSCALL_SWAP_CONTENDED : 7;
    }
    if (descriptor_mm_final_test) {
        assert(number == LINUX_SYS_MLOCK || number == LINUX_SYS_MLOCK2 ||
               number == LINUX_SYS_MMAP || number == LINUX_SYS_MREMAP);
        ++descriptor_mm_dispatch_calls;
        return -RELIEFOS_EAGAIN;
    }
    if(number==LINUX_SYS_MMAP) {
        assert(task==descriptor_dispatch_task);
        if((uint32_t)a3&LINUX_MAP_ANONYMOUS) {
            assert(!task->syscall_file && !task->syscall_pty.used);return (int64_t)a0;
        }
        struct task_file *source=task_file_for_io(task,(int32_t)a4);
        assert(source==descriptor_mmap_source && task->syscall_file==source);
        assert(source->node.first_cluster==0x1234);
        if(descriptor_mmap_retry_stage++==1) {
            task_discard_file_fd(task,(int32_t)a4);struct task_file *replacement=NULL;
            assert(task_allocate_fd(task,(int32_t)a4,&replacement)==(int32_t)a4);
            replacement->flags=TASK_FILE_FLAG_DEV_NULL;replacement->node.first_cluster=0x5678;
            return KERNEL_MMAP_FILE_IO_RETRY;
        }
        assert(task_file_for_fd(task,(int32_t)a4)->node.first_cluster==0x5678);return (int64_t)a0;
    }
    if (number == LINUX_SYS_DELETE_MODULE) {
        assert(task == descriptor_dispatch_task);
        assert(!strcmp((const char *)(uintptr_t)a0, "held_provider"));
        assert(a1 == LINUX_O_NONBLOCK);
        return -RELIEFOS_EWOULDBLOCK;
    }
    if(number==LINUX_SYS_FINIT_MODULE && descriptor_module_retry_stage) {
        struct task_file *source=task_file_for_io(task,(int)a0);
        assert(source==descriptor_module_source && task->syscall_file==source);
        assert(source->node.first_cluster==0x1234);
        if(descriptor_module_retry_stage++==1) {
            task_discard_file_fd(task,(int)a0);
            struct task_file *replacement;
            assert(task_allocate_fd(task,(int)a0,&replacement)==(int)a0);
            replacement->flags=TASK_FILE_FLAG_DEV_NULL;
            replacement->node.first_cluster=0x5678;
            return MODULE_FILE_IO_RETRY;
        }
        assert(task_file_for_fd(task,(int)a0)->node.first_cluster==0x5678);
        return -RELIEFOS_EAGAIN;
    }
    if (number == LINUX_SYS_INIT_MODULE || number == LINUX_SYS_FINIT_MODULE)
        return -RELIEFOS_EAGAIN; /* The initializer's final Linux errno. */
    if (number == LINUX_SYS_FCNTL)
        return syscall_legacy_descriptors(number, a0, a1, a2, a3, a4, a5);
    assert((number == LINUX_SYS_READ || number == LINUX_SYS_READV) &&
           task == descriptor_dispatch_task);
    struct task_file *file = task_file_for_io(task, (int)a0);
    assert(file && file->drm_file);
    if (number == LINUX_SYS_READV) {
        assert(a2 == 1);
        return syscall_vector_io(task,number,a0,a1,a2,a3,a4,a5);
    }
    return syscall_io_read(a0,a1,a2);
}
static int64_t descriptor_dispatch_clone(const struct trap_frame *frame,
                                         uint64_t flags, uint64_t stack,
                                         uint64_t parent_tid, uint64_t child_tid,
                                         uint64_t tls)
{ (void)frame; (void)flags; (void)stack; (void)parent_tid; (void)child_tid; (void)tls; abort(); }
static int64_t descriptor_dispatch_fork(const struct trap_frame *frame)
{ (void)frame; abort(); }
static int64_t descriptor_dispatch_vfork(const struct trap_frame *frame)
{ (void)frame; abort(); }

void usb_process_work(void) { }
void driver_manager_process_audio_faults(void) { }
void input_process_pending(void) { }
/* No task in this descriptor fixture owns a live CPU return reservation. */
void arch_set_user_fs(uint64_t base) { (void)base; abort(); }
/** @brief Host fixture has no guest GS base to capture on syscall admission. */
void arch_capture_user_gs(struct task *task) { (void)task; }
void storage_set_io_async_context(bool enabled) { (void)enabled; }
void storage_release_task_io(uint32_t pid) { (void)pid; }
int kernel_signal_queue_task(struct task *task, int signal_number)
{ (void)task; (void)signal_number; abort(); }

#define AUDIO_FIXTURE_REAL_WAIT
#define AUDIO_FIXTURE_NO_PTHREAD
#include "audio_fixture.h"
#include "audio_fake_card.h"
#include "audio_device_fixture.h"
#include "../../sound/core/pcm_internal.h"
extern struct audio_pcm pcm_slots[AUDIO_PCM_MAX];

struct descriptor_heap_record {struct descriptor_heap_record *next;void *memory;size_t bytes;};
static struct descriptor_heap_record *descriptor_heap_records;
/** @brief Translate only real fixture-owned heap allocations to modeled PFNs.
 * @param address Borrowed allocation alias, including unpublished PCM pages.
 * @return Modeled physical address or zero for unrelated/static/module data.
 */
uint64_t mm_virt_to_phys(const void *address)
{
    uintptr_t value=(uintptr_t)address;
    for(struct descriptor_heap_record *r=descriptor_heap_records;r;r=r->next) {
        uintptr_t base=(uintptr_t)r->memory;
        if(value>=base && value-base<r->bytes)return (uint64_t)value;
    }
    return 0;
}

/* Socket scheduling selects a host task; OFDs, queues, object handles and
 * sendmsg/recvmsg are production implementations. No case may park or signal. */
static struct task *descriptor_socket_task;
static struct task *descriptor_socket_current(void)
{ assert(descriptor_socket_task); return descriptor_socket_task; }
static void descriptor_socket_park(void) { abort(); }
static void descriptor_socket_sleep(uint64_t deadline) { (void)deadline; abort(); }
static int descriptor_socket_signal(uint32_t pid, int signal)
{ (void)pid; (void)signal; abort(); }
#define sched_current_task descriptor_socket_current
#define sched_block_current descriptor_socket_park
#define sched_sleep_current_until descriptor_socket_sleep
#define sched_signal_user_task descriptor_socket_signal
#include "../../kernel/syscall/ipc/socket.c"
#undef sched_current_task
#undef sched_block_current
#undef sched_sleep_current_until
#undef sched_signal_user_task

static int fail_allocation;
static unsigned pty_references;
static unsigned console_references;
void *kernel_malloc(size_t size) {
    if(fail_allocation)return NULL;
    void *memory=malloc(size);if(!memory)return NULL;
    struct descriptor_heap_record *record=malloc(sizeof(*record));assert(record);
    *record=(struct descriptor_heap_record){descriptor_heap_records,memory,size};descriptor_heap_records=record;return memory;
}
void kernel_free(void *memory) {
    if(!memory)return;
    struct descriptor_heap_record **at=&descriptor_heap_records;
    while(*at && (*at)->memory!=memory)at=&(*at)->next;
    /* Older ownership-transfer cases seed an OFD with libc-allocated memory;
     * those owners can be freed, but are never accepted as DMA backing. */
    if(*at){struct descriptor_heap_record *old=*at;*at=old->next;free(old);}
    free(memory);
}
/* Descriptor scheduling fixtures model a single active CPU, the BSP. */
uint32_t smp_cpu_count(void) { return 1; }
bool smp_cpu_online(uint32_t cpu) { return cpu == 0; }
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }
/* OSS tests bind a registered PCM. Legacy discovery reports no hardware;
 * entering a legacy backend after that result is a failure. */
void driver_manager_audio_get_state(struct reliefos_audio_state *state)
{ *state = (struct reliefos_audio_state){0}; }
int driver_manager_audio_configure(const struct reliefos_audio_format *format)
{ (void)format; abort(); }
long driver_manager_audio_write(const void *data, uint32_t count, uint32_t *status)
{ (void)data; (void)count; (void)status; abort(); }
int driver_manager_audio_acquire(uint32_t *generation, struct reliefos_audio_state *state)
{ assert(generation && state); return -ENODEV; }
void driver_manager_audio_release(uint32_t generation)
{ (void)generation; abort(); }
int driver_manager_audio_configure_bound(uint32_t generation,
                                         const struct reliefos_audio_format *format)
{ (void)generation; (void)format; abort(); }
long driver_manager_audio_write_bound(uint32_t generation, const void *data,
                                      uint32_t count, uint32_t *status)
{ (void)generation; (void)data; (void)count; (void)status; abort(); }
int driver_manager_audio_state_bound(uint32_t generation, struct reliefos_audio_state *state)
{ (void)generation; (void)state; abort(); }
/* Real DAC is linked. PTY metadata is enabled only by the ownership fixture.
 * Unrelated hardware/shmem entry points fail loudly at the provider boundary. */
uint64_t storage_volume_device(uint32_t volume){assert(!volume);return 1;}
int storage_inode_stat(const struct storage_node *node,struct linux_stat_abi *out){(void)node;(void)out;abort();}
int pty_get_node(uint32_t id,struct storage_node *node)
{
    assert(descriptor_pty_permissions_enabled && id==1);
    *node=(struct storage_node){.type=RELIEFOS_FS_TYPE_DEVICE,
        .flags=STORAGE_NODE_FLAG_PTY,.first_cluster=1};return 0;
}
int pty_inode_permissions(const struct storage_node *node,struct reliefos_permissions *value,bool write)
{
    assert(descriptor_pty_permissions_enabled && node->first_cluster==1);
    if(write)descriptor_pty_permissions=*value;else *value=descriptor_pty_permissions;
    return 0;
}
int32_t pty_create(uint32_t owner){(void)owner;abort();}
int pty_destroy(uint32_t owner,uint32_t id){(void)owner;(void)id;abort();}
void pty_open_controlling(uint32_t id,uint32_t caller,int readable){(void)id;(void)caller;(void)readable;abort();}
int storage_disk_block_busy(uint32_t disk,int32_t partition){(void)disk;(void)partition;abort();}
int drm_file_open(struct task *task,struct task_file *file)
{assert(task && file);file->drm_file=(struct drm_file *)(uintptr_t)1;return 0;}
int64_t drm_fd_ioctl(struct task *task,struct task_file *file,uint32_t request,uint64_t argument)
{(void)task;(void)file;(void)request;(void)argument;abort();}
int drm_character_mmap(struct task *task,struct task_file *file,uint64_t offset,uint64_t length,
                        uint32_t prot,uint64_t flags,struct device_mapping **out)
{(void)task;(void)file;(void)offset;(void)length;(void)prot;(void)flags;(void)out;abort();}
int64_t drm_prime_file_llseek(struct task_file *file,int64_t offset,uint32_t whence)
{(void)file;(void)offset;(void)whence;abort();}

int task_shm_attach(struct task_file *file,uint32_t flags){(void)file;(void)flags;abort();}
int task_shm_reopen(struct task_file *file,const struct vfs_path *path){(void)file;(void)path;abort();}
uint64_t input_evdev_cursor_now(void){abort();}
uint64_t input_evdev_event_generation_vt(uint32_t kind,uint64_t token,uint32_t vt)
{(void)kind;(void)token;(void)vt;return 0;}
/* The descriptor fixture does not model APIC delivery. */
void smp_send_reschedule(uint32_t cpu) { (void)cpu; }
bool power_acpi_pm_timer_read(uint32_t *count,uint32_t *mask)
{(void)count;(void)mask;return false;}
/* The inode/backend boundary for the regular-OFD writer lifetime regression. */
int storage_inode_get(const struct storage_node *node,struct storage_inode_ref **out)
{
    *out=NULL;
    if(node->flags&STORAGE_NODE_FLAG_TMPFS) {
        if(descriptor_inode_get_error)return descriptor_inode_get_error;
        assert(node->first_cluster==descriptor_inode.node.first_cluster);
        *out=&descriptor_inode;++descriptor_inode.references;
    }
    return 0;
}
int storage_inode_put(struct storage_inode_ref *inode)
{if(inode){assert(inode==&descriptor_inode && inode->references>1);--inode->references;}return 0;}
int storage_truncate_held_node(struct storage_node *node,uint64_t size)
{
    assert(node->first_cluster==descriptor_inode.node.first_cluster);++descriptor_truncates;
    if(descriptor_truncate_error)return descriptor_truncate_error;
    node->size=size;return 0;
}
int storage_disk_block_write(uint32_t disk_id, int32_t partition_index,
                             uint64_t offset, const void *buffer, uint32_t length,
                             uint32_t *out_written)
{ (void)disk_id; (void)partition_index; (void)offset; (void)buffer; (void)length; (void)out_written; abort(); }
int storage_disk_block_read(uint32_t disk_id,int32_t partition_index,uint64_t offset,
                               void *buffer,uint32_t length,uint32_t *read)
{(void)disk_id;(void)partition_index;(void)offset;(void)buffer;(void)length;(void)read;abort();}
int storage_sync_disk(uint32_t disk_id){(void)disk_id;abort();}
int64_t pty_write_input(uint32_t owner_pid, uint32_t pty_id,
                        const char *buffer, uint32_t length)
{ (void)owner_pid; (void)pty_id; (void)buffer; (void)length; abort(); }
int64_t pty_write_output(uint32_t pty_id, const char *buffer, uint32_t length)
{ (void)pty_id; (void)buffer; (void)length; abort(); }
int64_t pty_check_change(uint32_t pty_id, uint32_t caller_pid, int signal_number)
{ (void)pty_id; (void)caller_pid; (void)signal_number; abort(); }
int input_evdev_write(uint32_t device_kind, const void *buffer, uint32_t length)
{ (void)device_kind; (void)buffer; (void)length; abort(); }
void console_serial_write_len(const char *text, size_t length)
{ (void)text; (void)length; abort(); }
void console_write_len(const char *text, size_t length)
{ (void)text; (void)length; abort(); }
bool serial_com1_available(void) { return false; }
bool serial_tx_writable(void) { abort(); }
int serial_tx_user(const void *bytes, size_t length)
{ (void)bytes; (void)length; abort(); }
int task_pipe_write(struct task_file *file, const void *buffer, uint32_t length)
{
    assert(file && file->aux==0xf001 && transfer_pipe_mode);
    ++transfer_pipe_calls;
    bool wait=transfer_pipe_mode==1 ? transfer_pipe_calls==1 : transfer_pipe_calls==2;
    if(wait) {
        assert(!kernel_wait_queue_add(&transfer_pipe_waiters,descriptor_dispatch_task));
        return transfer_pipe_mode==1 ? KERNEL_SYSCALL_BLOCKED : -EAGAIN;
    }
    kernel_wait_queue_remove(&transfer_pipe_waiters,descriptor_dispatch_task);
    if(transfer_pipe_mode==2 && transfer_pipe_calls==1)length=1;
    assert(transfer_pipe_bytes+length<=sizeof(transfer_pipe_data));
    memcpy(transfer_pipe_data+transfer_pipe_bytes,buffer,length);transfer_pipe_bytes+=length;return (int)length;
}
/* This descriptor fixture exercises the staging-copy pipe stub above. Page
 * splice paths are covered by the production-pipe fixture and native probe. */
void task_pipe_unreserve(struct task_file *file, bool writing, uint32_t owner)
{ (void)file; (void)writing; (void)owner; }
void task_pipe_page_put(struct task_pipe_page *page) { assert(!page); }
struct task_pipe_page *task_pipe_page_alloc(struct task_file *file)
{ (void)file; abort(); }
struct task_pipe_page *task_pipe_page_pin(struct task *task, uint64_t address, int *error)
{ (void)task; (void)address; (void)error; abort(); }
void *task_pipe_page_bytes(struct task_pipe_page *page) { (void)page; abort(); }
int task_pipe_reserve(struct task_file *file, bool writing, bool nonblocking)
{ (void)file; (void)writing; (void)nonblocking; abort(); }
uint32_t task_pipe_peek(struct task_file *file, const void **bytes)
{ (void)file; (void)bytes; abort(); }
void task_pipe_consume(struct task_file *file, uint32_t count)
{ (void)file; (void)count; abort(); }
int task_pipe_append(struct task_file *file, struct task_pipe_page *page, uint32_t offset, uint32_t length)
{ (void)file; (void)page; (void)offset; (void)length; abort(); }
int task_pipe_link(struct task_file *input, struct task_file *output, uint32_t length,
                   bool nonblocking, bool duplicate)
{ (void)input; (void)output; (void)length; (void)nonblocking; (void)duplicate; abort(); }
int64_t drm_prime_file_rw(const struct task_file *file, bool writing)
{ (void)file; (void)writing; abort(); }
int task_shm_write(struct task_file *file, const void *buffer, uint32_t length)
{ (void)file; (void)buffer; (void)length; abort(); }
/* Ordinary-file vectors must never enter unrelated read-device backends. */
int kernel_random_fill(void *buffer,size_t length){(void)buffer;(void)length;abort();}
bool kernel_random_ready(void) { return false; }
int kernel_random_wait(bool nonblocking) { (void)nonblocking; return -LINUX_EAGAIN; }
void kernel_random_mix(const void *buffer, size_t length) { (void)buffer; (void)length; }
static struct linux_timespec descriptor_realtime;
uint64_t time_realtime_snapshot(struct linux_timespec *value)
{ if (value) *value = descriptor_realtime; return 0; }
bool ptrace_syscall_enter(struct task *task, struct trap_frame *frame)
{ (void)task; (void)frame; return false; }
bool ptrace_syscall_exit(struct task *task) { (void)task; return false; }
bool fsnotify_pipe_io_watched(const struct storage_node *node)
{ (void)node; return false; }
int kernel_signal_enqueue(struct task *task, bool process, int signal_number,
                          const struct linux_siginfo *info)
{ (void)task; (void)process; (void)signal_number; (void)info; abort(); }
int kernel_signal_fatal_pending(const struct task *task) { (void)task; return 0; }
int64_t pty_read_input(uint32_t id,char *buffer,uint32_t length)
{(void)id;(void)buffer;(void)length;abort();}
int64_t pty_read_output(uint32_t owner,uint32_t id,char *buffer,uint32_t length,
                        enum pty_read_phase *phase)
{(void)owner;(void)id;(void)buffer;(void)length;(void)phase;abort();}
int64_t task_signalfd_read(struct task *task,struct task_file *file,uint64_t buffer,uint64_t count)
{(void)task;(void)file;(void)buffer;(void)count;abort();}
int64_t task_signalfd_readv(struct task *task,struct task_file *file,uint64_t vectors,uint64_t count,uint32_t flags)
{(void)task;(void)file;(void)vectors;(void)count;(void)flags;abort();}
int input_evdev_read_vt(uint32_t kind,uint64_t *cursor,void *buffer,uint32_t length,uint64_t grab,uint32_t number)
{(void)kind;(void)cursor;(void)buffer;(void)length;(void)grab;(void)number;abort();}
int task_pipe_read(struct task_file *file,void *buffer,uint32_t length)
{(void)file;(void)buffer;(void)length;abort();}
int task_shm_read(struct task_file *file,void *buffer,uint32_t length)
{(void)file;(void)buffer;(void)length;abort();}
#include "../../kernel/syscall/io/file_io.c"
void task_pipe_release(struct task_file *file) { (void)file; }
void task_shm_release(struct task_file *file) { (void)file; }
/* AF_UNIX audio transfers must not enter storage or IPv4 backends. */
void task_packet_release(struct task_file *file) { (void)file; abort(); }
void task_udp_release(struct task_file *file) { (void)file; abort(); }
void net_socket_release_fd(int32_t handle) { (void)handle; abort(); }
struct net_namespace *net_socket_namespace(int32_t handle)
{ (void)handle; abort(); }
int64_t syscall_socket_mmsg(bool receiving, int fd, uint64_t vector,
                            uint32_t length, uint32_t flags, uint64_t timeout)
{ (void)receiving; (void)fd; (void)vector; (void)length; (void)flags; (void)timeout; abort(); }
int64_t syscall_udp(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                    uint64_t a3, uint64_t a4, uint64_t a5)
{ (void)number; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; abort(); }
int64_t syscall_packet(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                       uint64_t a3, uint64_t a4, uint64_t a5)
{ (void)number; (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5; abort(); }
int net_socket_open(struct reliefos_net_socket_open *request, uint32_t pid, uint32_t uid)
{ (void)request; (void)pid; (void)uid; abort(); }
int net_socket_connect_fd(int32_t handle, uint32_t ip, uint16_t port, bool nonblock)
{ (void)handle; (void)ip; (void)port; (void)nonblock; abort(); }
int net_socket_address(int32_t handle, uint32_t owner, uint32_t *local_ip,
                       uint16_t *local_port, uint32_t *remote_ip, uint16_t *remote_port)
{ (void)handle; (void)owner; (void)local_ip; (void)local_port; (void)remote_ip; (void)remote_port; abort(); }
int net_socket_shutdown_fd(int32_t handle, int how)
{ (void)handle; (void)how; abort(); }
int net_socket_close(struct reliefos_net_socket_close *request, uint32_t owner)
{ (void)request; (void)owner; abort(); }
void net_socket_pin_fd(int32_t handle) { (void)handle; abort(); }
/* The direct CLOSE regression retains the legacy descriptor dispatcher; these
 * unrelated branches remain unreachable in this fixture. */
int pty_lookup_vt_path(const char *path, struct storage_node *node)
{ (void)path; (void)node; return -2; }
int task_fifo_open(struct task *task, const struct storage_node *node,
                   uint32_t flags, const char *path)
{ (void)task; (void)node; (void)flags; (void)path; abort(); }
int task_pipe_open(struct task *task, const struct vfs_path *path, uint32_t flags)
{ (void)task; (void)path; (void)flags; abort(); }
int syscall_ipc_pipe(uint64_t user_ptr) { (void)user_ptr; abort(); }
int syscall_ipc_pipe2(uint64_t user_ptr, uint64_t flags)
{ (void)user_ptr; (void)flags; abort(); }
int task_shm_truncate(struct task_file *file, uint64_t size)
{ (void)file; (void)size; abort(); }
int64_t task_pipe_capacity(struct task_file *file, bool setting, uint32_t bytes)
{ (void)file; (void)setting; (void)bytes; abort(); }
int64_t task_shm_get_seals(const struct task_file *file) { (void)file; abort(); }
int task_shm_add_seals(struct task_file *file, uint32_t seals)
{ (void)file; (void)seals; abort(); }
int proc_lookup(const char *path, struct storage_node *out)
{ (void)path; (void)out; abort(); }
/* Host userspace-address boundary: the core copy/lookup still owns and checks
 * its operands; these mapped test strings have no guest page tables. */
size_t user_strlen(const char *text,size_t maximum)
{
    size_t length=0;
    while(length<maximum && user_range_ok((uintptr_t)text+length,1) && text[length])++length;
    return length;
}
int storage_inode_refresh(struct storage_node *node) { (void)node; abort(); }
int task_packet_recv(struct task_file *file, void *data, uint32_t length,
                     uint32_t flags, uint64_t address, uint64_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
int task_packet_send(struct task_file *file, const void *data, uint32_t length,
                     uint32_t flags, uint64_t address, uint32_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
int task_udp_recv(struct task_file *file, void *data, uint32_t length,
                  uint32_t flags, uint64_t address, uint64_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
int task_udp_send(struct task_file *file, const void *data, uint32_t length,
                  uint32_t flags, uint64_t address, uint32_t address_length)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; abort(); }
int task_udp_send_ex(struct task_file *file, const void *data, uint32_t length,
                     uint32_t flags, uint64_t address, uint32_t address_length,
                     const struct net_udp_tx_info *info)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)address_length; (void)info; abort(); }
struct net_namespace *task_udp_namespace(const struct task_file *file)
{ (void)file; abort(); }
uint32_t net_interface_for_ipv4(struct net_namespace *ns, uint32_t ip)
{ (void)ns; (void)ip; abort(); }
int net_interface_get_config(struct net_namespace *ns, uint32_t index,
                             struct reliefos_net_config *out)
{ (void)ns; (void)index; (void)out; abort(); }
short net_socket_poll_fd(int32_t handle, uint32_t owner, short events)
{ (void)handle; (void)owner; (void)events; abort(); }
uint32_t drm_prime_file_poll(const struct task_file *file, uint32_t events)
{ (void)file; (void)events; abort(); }
short task_pipe_poll(const struct task_file *file, short events)
{ (void)file; (void)events; abort(); }
short task_packet_poll(struct task_file *file, short events)
{ (void)file; (void)events; abort(); }
short task_udp_poll(struct task_file *file, short events)
{ (void)file; (void)events; abort(); }
short task_signalfd_poll(struct task *task, const struct task_file *file)
{ (void)task; (void)file; abort(); }
int input_evdev_available_vt(uint32_t kind, uint64_t cursor,
                             uint64_t grab_token, uint32_t vt)
{ (void)kind; (void)cursor; (void)grab_token; (void)vt; abort(); }
int pty_is_hungup(uint32_t pty_id) { (void)pty_id; return 0; }
static uint32_t descriptor_pty_input_available;
uint32_t pty_input_available(uint32_t pty_id)
{ return pty_id == 7 ? descriptor_pty_input_available : 0; }
bool pty_input_ready(uint32_t pty_id) { return pty_input_available(pty_id) != 0; }
short pty_poll_endpoint(uint32_t pty_id, bool master)
{
    short ready = POLLOUT | POLLWRNORM;
    return !master && pty_input_available(pty_id) ? ready | POLLIN | POLLRDNORM : ready;
}
uint32_t pty_vt_number(uint32_t pty_id) { (void)pty_id; return 1; }
uint64_t net_socket_get_timeout_ticks(int32_t handle, bool send)
{ (void)handle; (void)send; abort(); }
int net_socket_set_timeout_ticks(int32_t handle, bool send, uint64_t ticks)
{ (void)handle; (void)send; (void)ticks; abort(); }
int net_socket_error(int32_t handle, bool clear) { (void)handle; (void)clear; abort(); }
int net_socket_recv(struct reliefos_net_socket_io *request, uint32_t owner)
{ (void)request; (void)owner; abort(); }
int net_socket_send(struct reliefos_net_socket_io *request, uint32_t owner)
{ (void)request; (void)owner; abort(); }
uint64_t time_ticks(void) { return 100; }
void input_evdev_release(uint32_t kind, uint64_t token)
{ (void)kind; (void)token; }
void pty_reap_hungup(uint32_t id) { (void)id; }
static uint32_t descriptor_active_vt = 1;
uint32_t pty_vt_active(void) { return descriptor_active_vt; }
uint32_t pty_vt_id(uint32_t number) { return number >= 1 && number <= 6 ? number : 0; }
int pty_is_active(uint32_t id)
{ return id == 7 || id == 65536u || id == 0x7fffffffu; }
int pty_slave_open_allowed(uint32_t id) { return id == 7; }
/** @brief Identify the fixture's legacy PTY endpoints.
 * @param id Unused endpoint ID. @return Zero for the modeled legacy endpoints. */
int pty_is_devpts(uint32_t id) { (void)id; return 0; }
int pty_transfer_get(uint32_t id, uint32_t endpoint)
{
    assert(endpoint == TASK_PTY_ENDPOINT_SLAVE);
    if (id >= 1 && id <= 6) ++console_references;
    else { assert(id == 7); ++pty_references; }
    return 0;
}
void pty_transfer_put(uint32_t id, uint32_t endpoint)
{
    assert(endpoint == TASK_PTY_ENDPOINT_SLAVE);
    if (id >= 1 && id <= 6) { assert(console_references); --console_references; }
    else { assert(id == 7 && pty_references); --pty_references; }
}
bool user_range_ok(uint64_t address, uint64_t length)
{ return address >= 4096 && length <= UINT64_MAX - address; }
int user_range_readable(uint64_t address, uint64_t length)
{ return user_range_ok(address, length) ? 0 : -LINUX_EFAULT; }
bool user_range_writable(uint64_t address, uint64_t length)
{ return user_range_ok(address, length); }

/** @brief Model descriptor fixture pages as direct host aliases.
 * @param as Unused fixture root. @param va User address. @return Aligned host page.
 */
uint64_t address_space_user_page_phys(const struct address_space *as, uint64_t va)
{ (void)as; return va & ~4095ULL; }
/** @brief Model a writable ordinary descriptor fixture page.
 * @param as Unused fixture root. @param va Unused user address. @return Page flags.
 */
uint64_t address_space_user_page_flags(const struct address_space *as, uint64_t va)
{ (void)as; (void)va; return RELIEFNT_PAGE_PRESENT | RELIEFNT_PAGE_USER | RELIEFNT_PAGE_WRITABLE; }
/** @brief Translate a fixture frame to its host alias. @param phys Address. @return Alias. */
void *mm_phys_to_virt(uint64_t phys) { return (void *)(uintptr_t)phys; }
/** @brief Report a fixture mapping owner. @param phys Frame. @return One owner. */
uint32_t mm_page_refcount(uint64_t phys) { (void)phys; return 1; }
/** @brief Retain a fixture mapping. @param phys Frame with host-process lifetime. */
void mm_retain_page(uint64_t phys) { (void)phys; ++descriptor_stage_references; }
/** @brief Release a fixture mapping. @param phys Frame with host-process lifetime. */
void mm_free_page(uint64_t phys)
{ (void)phys; assert(descriptor_stage_references && (!descriptor_require_stage_drain || descriptor_stage_drained)); --descriptor_stage_references; }
/** @brief Report that descriptor fixture pages are not cache-owned.
 * @param phys Frame. @return Negative cache miss.
 */
int page_cache_retain(uint64_t phys) { (void)phys; return -1; }
/** @brief Reject an unexpected cache reference. @param phys Frame. */
void page_cache_release(uint64_t phys) { (void)phys; abort(); }

static int64_t descriptor_control_value;
static uint32_t descriptor_control_count(void *opaque)
{ (void)opaque; return 1; }
static int descriptor_control_info(void *opaque, uint32_t control,
                                    struct audio_control_info *info)
{
    (void)opaque;
    assert(control == 0);
    *info = (struct audio_control_info){.id = 1, .type = AUDIO_CONTROL_INTEGER,
        .count = 1, .min = 0, .max = 40, .step = 1,
        .access = AUDIO_CONTROL_READ | AUDIO_CONTROL_WRITE};
    strcpy(info->name, "Playback Volume");
    return 0;
}
static int descriptor_control_read(void *opaque, uint32_t control,
                                    struct audio_control_value *value)
{
    (void)opaque; assert(control == 0);
    *value = (struct audio_control_value){.values = {descriptor_control_value}};
    return 0;
}
static int descriptor_control_write(void *opaque, uint32_t control,
                                     const struct audio_control_value *value)
{
    (void)opaque; assert(control == 0);
    descriptor_control_value = value->values[0];
    return 0;
}

/** @brief Allocate a fixture task with descriptor capacity and unlimited file size.
 * @param pid Fixture task identifier.
 * @return Owned zero-initialized task with the modeled resource limits set. */
static struct task *descriptor_audio_task(uint32_t pid)
{
    struct task *task = calloc(1, sizeof(*task));
    assert(task);
    task->pid = pid;
    task->limits.nofile.rlim_cur = 64;
    task->limits.fsize.rlim_cur = LINUX_RLIM_INFINITY;
    return task;
}

/** @brief Verify AF_UNIX socket allocation is not capped by the legacy slot count. */
static void test_unix_socket_registry_growth(void)
{
    enum { SOCKETS = 40 };
    struct unix_socket *sockets[SOCKETS];
    for (unsigned i = 0; i < SOCKETS; ++i) {
        sockets[i] = unix_alloc(1000u + i, SOCK_DGRAM, NULL);
        assert(sockets[i]);
        for (unsigned j = 0; j < i; ++j) {
            assert(sockets[i] != sockets[j]);
            assert(sockets[i]->handle != sockets[j]->handle);
        }
    }
    for (unsigned i = 0; i < SOCKETS; ++i)
        unix_release_handle(sockets[i]->handle);
    assert(!unix_sockets);
    puts("PASS AF_UNIX registry grows beyond the former 32 sockets and releases stable handles");
}

/** @brief Preserve counted abstract names and socket scope across task changes. */
static void test_unix_network_namespace(void)
{
    struct task *task = descriptor_audio_task(1802);
    struct user_namespace *owner = NULL;
    struct net_namespace *first = NULL, *second = NULL;
    assert(!user_namespace_create(task, &owner));
    assert(!net_namespace_create(owner, &first));
    assert(!net_namespace_create(NULL, &second));
    assert(owner->references == 2 && first->references == 1 && second->references == 1);
    assert(net_namespace_create(owner, NULL) == -LINUX_EINVAL);
    struct net_namespace *failed = first;
    fail_allocation = 1;
    assert(net_namespace_create(owner, &failed) == -LINUX_ENOMEM && !failed);
    fail_allocation = 0;
    assert(owner->references == 2 && first->references == 1);

    descriptor_socket_task = task;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    const char name[] = "scope\0counted";
    memcpy(address.sun_path + 1, name, sizeof(name) - 1);
    socklen_t length = offsetof(struct sockaddr_un, sun_path) + sizeof(name);
    int initial_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_DGRAM, 0, 0, 0, 0);
    assert(initial_fd >= 0);
    assert(!syscall_socket_dispatch(__NR_bind, initial_fd, (uintptr_t)&address, length, 0, 0, 0));

    task->net_ns = net_namespace_get(first);
    int first_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_DGRAM, 0, 0, 0, 0);
    assert(first_fd >= 0);
    assert(!syscall_socket_dispatch(__NR_bind, first_fd, (uintptr_t)&address, length, 0, 0, 0));
    int duplicate_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_DGRAM, 0, 0, 0, 0);
    assert(duplicate_fd >= 0);
    assert(syscall_socket_dispatch(__NR_bind, duplicate_fd, (uintptr_t)&address, length, 0, 0, 0) == -LINUX_EADDRINUSE);

    net_namespace_put(task->net_ns);
    task->net_ns = net_namespace_get(second);
    int second_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_DGRAM, 0, 0, 0, 0);
    assert(second_fd >= 0);
    struct unix_socket *first_socket = unix_from_file(task_file_for_fd(task, first_fd));
    struct unix_socket *second_socket = unix_from_file(task_file_for_fd(task, second_fd));
    struct unix_socket *peer = NULL;
    assert(unix_packet_peer(second_socket, &address, length, &peer) == -LINUX_ECONNREFUSED);
    assert(!syscall_socket_dispatch(__NR_bind, second_fd, (uintptr_t)&address, length, 0, 0, 0));
    assert(!unix_packet_peer(first_socket, &address, length, &peer) && peer == first_socket);
    assert(!unix_packet_peer(second_socket, &address, length, &peer) && peer == second_socket);

    /* Transferring the OFD preserves its creator scope in a different task. */
    struct task_file transferred = {0};
    assert(!task_file_reference(&transferred, task_file_for_fd(task, first_fd)));
    struct task *receiver = descriptor_audio_task(1803);
    receiver->net_ns = net_namespace_get(second);
    descriptor_socket_task = receiver;
    assert(!unix_packet_peer(unix_from_file(task_file_description(&transferred)), &address, length, &peer));
    assert(peer == first_socket);
    clear_task_file(&transferred);
    net_namespace_put(receiver->net_ns);
    free(receiver);
    descriptor_socket_task = task;

    char proc[2048] = {0}, visible[64], hidden[64];
    struct text_stream stream = {.buffer = proc, .capacity = sizeof(proc) - 1};
    unix_proc_emit(&stream);
    snprintf(visible, sizeof(visible), " %llu ", (unsigned long long)((1ULL << 60) | second_socket->handle));
    snprintf(hidden, sizeof(hidden), " %llu ", (unsigned long long)((1ULL << 60) | first_socket->handle));
    assert(strstr(proc, visible) && !strstr(proc, hidden));

    /* A listener keeps its original scope even after its owner changes scope. */
    address.sun_path[1] = 'l';
    int listener_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_STREAM, 0, 0, 0, 0);
    int client_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_STREAM, 0, 0, 0, 0);
    assert(listener_fd >= 0 && client_fd >= 0);
    assert(!syscall_permissions(NULL, task, LINUX_SYS_FCHMOD, listener_fd, 0, 0, 0, 0));
    assert(!syscall_socket_dispatch(__NR_bind, listener_fd, (uintptr_t)&address, length, 0, 0, 0));
    assert(!syscall_socket_dispatch(__NR_listen, listener_fd, 1, 0, 0, 0, 0));
    net_namespace_put(task->net_ns);
    task->net_ns = net_namespace_get(first);
    assert(!syscall_socket_dispatch(__NR_connect, client_fd, (uintptr_t)&address, length, 0, 0, 0));
    uint32_t fsuid = task->fsuid, fsgid = task->fsgid;
    task->fsuid = 1234;
    task->fsgid = 5678;
    int accepted_fd = (int)syscall_socket_dispatch(__NR_accept, listener_fd, 0, 0, 0, 0, 0);
    assert(accepted_fd >= 0);
    struct linux_stat_abi accepted_stat;
    assert(!linux_stat_from_fd(task, accepted_fd, false, &accepted_stat));
    assert(accepted_stat.st_mode == (LINUX_S_IFSOCK | 0777) &&
           accepted_stat.st_uid == 1234 && accepted_stat.st_gid == 5678);
    task->fsuid = fsuid;
    task->fsgid = fsgid;
    memset(proc, 0, sizeof(proc));
    stream = (struct text_stream){.buffer = proc, .capacity = sizeof(proc) - 1};
    unix_proc_emit(&stream);
    snprintf(hidden, sizeof(hidden), " %llu ", (unsigned long long)task_file_for_fd(task, accepted_fd)->socket_ino);
    assert(!strstr(proc, hidden));

    uint64_t references = first->references;
    fail_allocation = 1;
    assert(syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_STREAM, 0, 0, 0, 0) == -LINUX_ENOMEM);
    fail_allocation = 0;
    assert(first->references == references);
    struct task_file *occupied;
    while (task_allocate_fd(task, 0, &occupied) >= 0) {}
    assert(syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_STREAM, 0, 0, 0, 0) == -LINUX_EMFILE);
    assert(first->references == references);
    syscall_release_task_files(task);
    assert(!unix_sockets && first->references == 2 && second->references == 1);
    net_namespace_put(task->net_ns);
    task->net_ns = NULL;
    net_namespace_put(first);
    net_namespace_put(second);
    assert(owner->references == 1);
    user_namespace_put(owner);
    sched_task_file_release(task);
    descriptor_socket_task = NULL;
    free(task);
    puts("PASS network namespace owner, counted UNIX isolation, OFD transfer, accept scope and rollback");
}

/** @brief Verify Linux AF_UNIX backlog zero, one, and negative boundaries. */
static void test_unix_listener_backlog_boundaries(void)
{
    struct task *task = descriptor_audio_task(1801);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    descriptor_socket_task = task;

    const char zero_name[] = "net-backlog-zero";
    __builtin_memcpy(address.sun_path + 1, zero_name, sizeof(zero_name) - 1);
    socklen_t address_length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                           1 + sizeof(zero_name) - 1);
    int listener_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
        SOCK_STREAM, 0, 0, 0, 0);
    assert(listener_fd >= 0);
    assert(syscall_socket_dispatch(__NR_bind, listener_fd,
        (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    assert(syscall_socket_dispatch(__NR_listen, listener_fd, 0, 0, 0, 0, 0) == 0);
    struct unix_socket *listener = unix_from_file(task_file_for_fd(task, listener_fd));
    char proc[1024] = {0}, identity[64];
    struct text_stream stream = {.buffer = proc, .capacity = sizeof(proc) - 1};
    unix_proc_emit(&stream);
    struct task_file *socket_file = task_file_for_fd(task, listener_fd);
    snprintf(identity, sizeof(identity), " %llu ", (unsigned long long)socket_file->socket_ino);
    assert(strstr(proc, "0000000000000000:") && strstr(proc, identity));
    assert(socket_file->socket_ino == ((1ULL << 60) | listener->handle));
    struct linux_stat_abi metadata;
    metadata = (struct linux_stat_abi){0};
    linux_stat_fd_type(&metadata, socket_file);
    assert(metadata.st_ino == socket_file->socket_ino &&
           (metadata.st_mode & LINUX_S_IFMT) == LINUX_S_IFSOCK);

    assert(listener->backlog == 0 && listener->pending_limit == 1);
    int zero_clients[2];
    for (unsigned i = 0; i < 2; ++i) {
        zero_clients[i] = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
            SOCK_STREAM | SOCK_NONBLOCK, 0, 0, 0, 0);
        assert(zero_clients[i] >= 0);
    }
    assert(syscall_socket_dispatch(__NR_connect, zero_clients[0],
        (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    listener = unix_from_file(task_file_for_fd(task, listener_fd));
    assert(listener->pending_count == 1);
    assert(syscall_socket_dispatch(__NR_connect, zero_clients[1],
        (uintptr_t)&address, address_length, 0, 0, 0) == -RELIEFOS_EAGAIN);
    int accepted = (int)syscall_socket_dispatch(__NR_accept, listener_fd,
        0, 0, 0, 0, 0);
    assert(accepted >= 0);
    task_discard_file_fd(task, accepted);
    task_discard_file_fd(task, zero_clients[0]);
    task_discard_file_fd(task, zero_clients[1]);
    task_discard_file_fd(task, listener_fd);

    const char one_name[] = "net-backlog-one";
    address = (struct sockaddr_un){.sun_family = AF_UNIX};
    __builtin_memcpy(address.sun_path + 1, one_name, sizeof(one_name) - 1);
    address_length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                 1 + sizeof(one_name) - 1);
    listener_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
        SOCK_STREAM, 0, 0, 0, 0);
    assert(listener_fd >= 0);
    assert(syscall_socket_dispatch(__NR_bind, listener_fd,
        (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    assert(syscall_socket_dispatch(__NR_listen, listener_fd, 1, 0, 0, 0, 0) == 0);
    listener = unix_from_file(task_file_for_fd(task, listener_fd));
    assert(listener->backlog == 1 && listener->pending_limit == 2);
    int one_clients[3];
    for (unsigned i = 0; i < 3; ++i) {
        one_clients[i] = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
            SOCK_STREAM | SOCK_NONBLOCK, 0, 0, 0, 0);
        assert(one_clients[i] >= 0);
    }
    for (unsigned i = 0; i < 2; ++i) {
        assert(syscall_socket_dispatch(__NR_connect, one_clients[i],
            (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    }
    listener = unix_from_file(task_file_for_fd(task, listener_fd));
    assert(listener->pending_count == 2);
    assert(syscall_socket_dispatch(__NR_connect, one_clients[2],
        (uintptr_t)&address, address_length, 0, 0, 0) == -RELIEFOS_EAGAIN);
    for (unsigned i = 0; i < 2; ++i) {
        accepted = (int)syscall_socket_dispatch(__NR_accept, listener_fd,
            0, 0, 0, 0, 0);
        assert(accepted >= 0);
        task_discard_file_fd(task, accepted);
    }
    for (unsigned i = 0; i < 3; ++i) task_discard_file_fd(task, one_clients[i]);
    task_discard_file_fd(task, listener_fd);

    const char negative_name[] = "net-backlog-negative";
    address = (struct sockaddr_un){.sun_family = AF_UNIX};
    __builtin_memcpy(address.sun_path + 1, negative_name, sizeof(negative_name) - 1);
    address_length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                 1 + sizeof(negative_name) - 1);
    listener_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
        SOCK_STREAM, 0, 0, 0, 0);
    assert(listener_fd >= 0);
    assert(syscall_socket_dispatch(__NR_bind, listener_fd,
        (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    assert(syscall_socket_dispatch(__NR_listen, listener_fd,
        (uint64_t)(int64_t)-1, 0, 0, 0, 0) == 0);
    listener = unix_from_file(task_file_for_fd(task, listener_fd));
    assert(listener->backlog == 4096 && listener->pending_limit == 4097);
    assert(unix_pending_reserve(listener, 4097) == 0);
    assert(listener->pending_capacity == 4097);
    listener->pending_count = 4096;
    int last_client = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
        SOCK_STREAM | SOCK_NONBLOCK, 0, 0, 0, 0);
    int overflow_client = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
        SOCK_STREAM | SOCK_NONBLOCK, 0, 0, 0, 0);
    assert(last_client >= 0 && overflow_client >= 0);
    assert(syscall_socket_dispatch(__NR_connect, last_client,
        (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    assert(listener->pending_count == 4097);
    uint32_t last_server = listener->pending[4096];
    assert(syscall_socket_dispatch(__NR_connect, overflow_client,
        (uintptr_t)&address, address_length, 0, 0, 0) == -RELIEFOS_EAGAIN);
    listener->pending[0] = last_server;
    listener->pending_count = 1;
    accepted = (int)syscall_socket_dispatch(__NR_accept, listener_fd,
        0, 0, 0, 0, 0);
    assert(accepted >= 0);
    task_discard_file_fd(task, accepted);
    task_discard_file_fd(task, last_client);
    task_discard_file_fd(task, overflow_client);
    task_discard_file_fd(task, listener_fd);

    assert(!unix_sockets);
    descriptor_socket_task = NULL;
    sched_task_file_release(task);
    free(task);
    puts("PASS AF_UNIX listen backlog zero, one, and negative Linux capacity boundaries");
}

/** @brief Verify listen accepts a Linux-sized backlog beyond the old eight entries. */
static void test_unix_listener_backlog_growth(void)
{
    enum { CLIENTS = 12 };
    struct task *task = descriptor_audio_task(1800);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    const char name[] = "net-backlog";
    socklen_t address_length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
                                           1 + sizeof(name) - 1);
    int client_fds[CLIENTS];
    __builtin_memcpy(address.sun_path + 1, name, sizeof(name) - 1);
    descriptor_socket_task = task;
    int listener_fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX,
        SOCK_STREAM, 0, 0, 0, 0);
    assert(listener_fd >= 0);
    assert(syscall_socket_dispatch(__NR_bind, listener_fd,
        (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    assert(syscall_socket_dispatch(__NR_listen, listener_fd, 20, 0, 0, 0, 0) == 0);
    assert(unix_from_file(task_file_for_fd(task, listener_fd))->backlog == 20);
    assert(unix_from_file(task_file_for_fd(task, listener_fd))->pending_limit == 21);
    assert(syscall_socket_dispatch(__NR_listen, listener_fd, 5000, 0, 0, 0, 0) == 0);
    assert(unix_from_file(task_file_for_fd(task, listener_fd))->backlog == 4096);
    assert(unix_from_file(task_file_for_fd(task, listener_fd))->pending_limit == 4097);
    assert(syscall_socket_dispatch(__NR_listen, listener_fd, 20, 0, 0, 0, 0) == 0);
    for (unsigned i = 0; i < CLIENTS; ++i) {
        client_fds[i] = (int)syscall_socket_dispatch(__NR_socket,
            AF_UNIX, SOCK_STREAM, 0, 0, 0, 0);
        assert(client_fds[i] >= 0);
        assert(syscall_socket_dispatch(__NR_connect, client_fds[i],
            (uintptr_t)&address, address_length, 0, 0, 0) == 0);
    }
    struct unix_socket *listener = unix_from_file(task_file_for_fd(task, listener_fd));
    assert(listener->pending_count == CLIENTS);
    for (unsigned i = 0; i < CLIENTS; ++i) {
        int accepted = (int)syscall_socket_dispatch(__NR_accept, listener_fd,
            0, 0, 0, 0, 0);
        assert(accepted >= 0);
        task_discard_file_fd(task, accepted);
        task_discard_file_fd(task, client_fds[i]);
    }
    task_discard_file_fd(task, listener_fd);
    assert(!unix_sockets);
    descriptor_socket_task = NULL;
    sched_task_file_release(task);
    free(task);
    puts("PASS AF_UNIX listen backlog grows beyond eight, clamps at Linux somaxconn, and accepts twelve queued clients");
}

#include "../../sound/core/file.c"
#include "../../drivers/video/drm/event_io.c"
#include "../../drivers/video/drm/file_ops.c"
static int descriptor_character_open(struct task *task,struct task_file *file)
{
    struct linux_stat_abi status={.st_mode=LINUX_S_IFCHR};devfs_stat_identity(&status,&file->node);
    return character_file_open(status.st_rdev,task,file,&file->character_file);
}
static int descriptor_audio_open(struct task *task, uint32_t card, int control)
{
    struct task_file *file;
    int fd = task_allocate_fd(task, 0, &file);
    assert(fd == 3);
    file->flags = TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_RDWR;
    file->node = (struct storage_node){.type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE | (control ? STORAGE_NODE_FLAG_AUDIO_CONTROL : STORAGE_NODE_FLAG_AUDIO_PCM),
        .first_cluster = STORAGE_DEV_KIND_AUDIO,
        .volume_id = control ? card : AUDIO_DEVICE_VOLUME_ID(card, 0, AUDIO_PLAYBACK)};
    assert(!descriptor_character_open(task,file));
    if (!control) audio_test_configure_file(file);
    return fd;
}

/* Missing final close must leave the observer locked out; premature close
 * must break the child/pinned read. These test actual syscall OFD helpers. */
static void test_audio_control_descriptions(void)
{
    struct audio_test_card card = {0};
    struct audio_card_ops ops = audio_test_ops;
    ops.control_count = descriptor_control_count;
    ops.control_info = descriptor_control_info;
    ops.control_read = descriptor_control_read;
    ops.control_write = descriptor_control_write;
    struct audio_card_identity identity = {.id = "ofd", .name = "ofd-test"};
    assert(audio_register_card_owned(&identity, &ops, &card, 0x7a, &card.id) == 0);
    struct task *parent = descriptor_audio_task(1000), *child = descriptor_audio_task(1001);
    struct task *observer = descriptor_audio_task(1002);
    int fd = descriptor_audio_open(parent, card.id, 1);
    int observer_fd = descriptor_audio_open(observer, card.id, 1);
    struct task_file *source = task_file_for_fd(parent, fd);
    struct task_file *independent = task_file_for_fd(observer, observer_fd);
    struct snd_ctl_elem_id id = {.numid = 1, .iface = SNDRV_CTL_ELEM_IFACE_MIXER};
    struct snd_ctl_elem_info info = {.id = id};
    assert(audio_alsa_control_ioctl(source->audio_control_file, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0);
    assert(info.owner == -1 && !(info.access & (SNDRV_CTL_ELEM_ACCESS_LOCK | SNDRV_CTL_ELEM_ACCESS_OWNER)));
    assert(audio_control_ioctl(parent, source, SNDRV_CTL_IOCTL_ELEM_LOCK, (uintptr_t)&id) == 0);
    info = (struct snd_ctl_elem_info){.id = id};
    assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0);
    assert(info.owner == 1000 && (info.access & SNDRV_CTL_ELEM_ACCESS_LOCK));
    assert(!(info.access & SNDRV_CTL_ELEM_ACCESS_OWNER));
    int subscribe = 1;
    assert(audio_alsa_control_ioctl(source->audio_control_file, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &subscribe) == 0);
    struct snd_ctl_elem_value value = {.id = id, .value.integer.value = {25}};
    assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == -EPERM);
    fail_allocation = 1;
    assert(task_duplicate_file_fd(parent, fd, 0, 0) == -RELIEFOS_ENOMEM);
    assert(!source->description && !task_file_for_fd(parent, 4));
    fail_allocation = 0;
    int duplicate = task_duplicate_file_fd(parent, fd, 0, 0);
    assert(duplicate == 4);
    source = task_file_for_fd(parent, fd);
    assert(source == task_file_for_fd(parent, duplicate) && source->references == 2);
    child->fd_table = parent->fd_table;
    assert(syscall_clone_task_files(parent, child) == 0);
    assert(source == task_file_for_fd(child, fd) && source->references == 4);
    info = (struct snd_ctl_elem_info){.id = id};
    assert(audio_alsa_control_ioctl(source->audio_control_file, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0);
    assert(info.owner == 1000 && (info.access & SNDRV_CTL_ELEM_ACCESS_OWNER));
    assert(audio_alsa_control_ioctl(task_file_for_fd(child, duplicate)->audio_control_file,
                                    SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == 0);
    struct snd_ctl_event event;
    assert(audio_control_read_file(task_file_for_fd(child, fd)->audio_control_file, &event, sizeof(event)) == sizeof(event));
    assert(event.data.elem.id.numid == 1 && event.data.elem.mask == 1);
    assert(audio_control_read_file(source->audio_control_file, &event, sizeof(event)) == -EAGAIN);
    assert(!task_begin_syscall_io(parent, LINUX_SYS_IOCTL, fd, 0));
    assert(parent->syscall_file == task_file_description(source));
    assert(source->references == 5);
    clear_task_files(parent);
    clear_task_files(child);
    assert(source->references == 1);
    assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == -EPERM);
    audio_control_changed(card.id, 0);
    assert(audio_control_read_file(parent->syscall_file->audio_control_file, &event, sizeof(event)) == sizeof(event));
    task_release_syscall_file(parent);
    assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == 0);
    info = (struct snd_ctl_elem_info){.id = id};
    assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0);
    assert(info.owner == -1 && !(info.access & (SNDRV_CTL_ELEM_ACCESS_LOCK | SNDRV_CTL_ELEM_ACCESS_OWNER)));
    clear_task_files(observer);
    sched_task_file_release(parent); sched_task_file_release(child); sched_task_file_release(observer);
    free(parent); free(child); free(observer);
    assert(audio_unregister_card(card.id, 0) == 0);
    puts("PASS actual control OFD: dup/fork shared queue/owner, ENOMEM rollback, I/O pin and final unlock");
}

static void test_audio_pcm_descriptions(void)
{
    struct audio_test_card card;
    audio_test_card_init(&card);
    struct task *parent = descriptor_audio_task(1100), *child = descriptor_audio_task(1101);
    int fd = descriptor_audio_open(parent, card.id, 0);
    assert(task_duplicate_file_fd(parent, fd, 0, 0) == 4);
    child->fd_table = parent->fd_table;
    assert(syscall_clone_task_files(parent, child) == 0);
    struct task_file *source = task_file_for_fd(parent, fd);
    assert(!task_begin_syscall_io(parent, LINUX_SYS_IOCTL, fd, 0));
    assert(parent->syscall_file == task_file_description(source));
    assert(card.open_count == 1 && card.close_count == 0);
    clear_task_files(parent); clear_task_files(child);
    assert(!syscall_ioctl_resolve_fd(parent, fd));
    assert(task_file_for_io(parent, fd) == parent->syscall_file);
    struct task_file *replacement;
    assert(task_allocate_fd(parent, 0, &replacement) == fd);
    replacement->used = 1;
    replacement->flags = TASK_FILE_FLAG_DEV_NULL;
    assert(!task_begin_syscall_io(parent, LINUX_SYS_IOCTL, fd, 0));
    assert(task_file_for_io(parent, fd) != task_file_for_fd(parent, fd));
    assert(card.close_count == 0 && audio_unregister_card(card.id, 0) == -EBUSY);
    uint8_t samples[4] = {0};
    assert(audio_device_write(NULL, parent->syscall_file, samples, sizeof(samples)) == 4);
    task_release_syscall_file(parent);
    clear_task_files(parent);
    assert(card.close_count == 1 && audio_unregister_card(card.id, 0) == 0);
    sched_task_file_release(parent); sched_task_file_release(child);
    free(parent); free(child);
    puts("PASS actual PCM OFD: dup/fork/exit retain stream until last in-flight I/O reference");
}

static void descriptor_socket_pair(struct task *sender, struct task *receiver,
                                    int *send_fd, int *receive_fd)
{
    struct unix_socket *left = unix_alloc(sender->pid, SOCK_DGRAM, sender->net_ns);
    struct unix_socket *right = unix_alloc(receiver->pid, SOCK_DGRAM, receiver->net_ns);
    assert(left && right);
    left->state = right->state = UNIX_SOCKET_CONNECTED;
    left->peer_handle = right->handle;
    right->peer_handle = left->handle;
    *send_fd = unix_alloc_fd(sender, left);
    *receive_fd = unix_alloc_fd(receiver, right);
    assert(*send_fd == 4 && *receive_fd == 3);
    unix_release_handle(left->handle);
    unix_release_handle(right->handle);
}

static void test_audio_oss_descriptions(void)
{
    struct audio_test_card card;
    audio_test_card_init(&card);
    struct task *parent = descriptor_audio_task(1200), *child = descriptor_audio_task(1201);
    struct task_file *file;
    int fd = task_allocate_fd(parent, 0, &file);
    file->flags = TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_WRONLY;
    file->node = (struct storage_node){.type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE, .first_cluster = STORAGE_DEV_KIND_AUDIO};
    assert(!descriptor_character_open(parent,file));
    assert(card.open_count == 1 && audio_unregister_card(card.id, 0) == -EBUSY);
    assert(task_duplicate_file_fd(parent, fd, 0, 0) == 4);
    child->fd_table = parent->fd_table;
    assert(!syscall_clone_task_files(parent, child));
    assert(!task_begin_syscall_io(parent, LINUX_SYS_IOCTL, fd, 0));
    struct task_file *held = parent->syscall_file;
    assert(held == task_file_for_fd(child, 4));
    assert(!audio_oss_ioctl(child, task_file_for_fd(child, 4), SNDCTL_DSP_NONBLOCK, 0));
    assert(held->flags & RELIEFOS_O_NONBLOCK);
    clear_task_files(parent); clear_task_files(child);
    assert(card.close_count == 0 && audio_unregister_card(card.id, 0) == -EBUSY);
    uint8_t data[4] = {0};
    assert(audio_oss_write(NULL, held, data, sizeof(data)) == sizeof(data));
    task_release_syscall_file(parent);
    assert(card.close_count == 1 && !audio_unregister_card(card.id, 0));
    sched_task_file_release(parent); sched_task_file_release(child);
    free(parent); free(child);
    puts("PASS actual OSS OFD: open lease, shared NONBLOCK, dup/fork/exit and final ioctl pin release");
}

static void test_audio_write_batch(void)
{
    struct audio_test_card card;
    audio_test_card_init(&card);
    struct task *task = descriptor_audio_task(1300);
    struct task_file *file;
    assert(task_allocate_fd(task, 0, &file) >= 0);
    file->flags = TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_WRONLY | RELIEFOS_O_NONBLOCK;
    file->node = (struct storage_node){.type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE, .first_cluster = STORAGE_DEV_KIND_AUDIO};
    assert(!descriptor_character_open(task,file));
    int fragments = (8 << 16) | 13; /* A 64 KiB ring on the bounded fake card. */
    assert(!audio_oss_ioctl(task, file, SNDCTL_DSP_SETFRAGMENT, (uintptr_t)&fragments));
    uint8_t data[98304]; /* Entire large partial-write request stays readable. */
    for (unsigned i = 0; i < sizeof(data); ++i) data[i] = (uint8_t)(i * 13u);
    /* One real Doom block must reach the OSS core in one bounded syscall
     * request, rather than five forced 4 KiB returns/scheduling boundaries. */
    uint32_t length = task_device_write_length(file, 5120u * 4u);
    assert(length == 5120u * 4u);
    assert(audio_oss_write(NULL, file, data, length) == (int)length);
    assert(card.prepared_dma.bytes == 65536u);
    assert(!memcmp(card.prepared_dma.kernel, data, length));
    assert(task_device_write_length(file, UINT64_MAX) == 32768u);
    assert(task_device_write_length(file, 0) == 0);
    assert(task_device_write_length(file, 3) == 3);
    assert(audio_oss_write(NULL, file, data + length, 32768u) == 32768);
    uint32_t remaining = 65536u - length - 32768u;
    assert(audio_oss_write(NULL, file, data + length + 32768u, 32768u) == (int)remaining);
    assert(!memcmp(card.prepared_dma.kernel, data, 65536u));
    assert(audio_oss_write(NULL, file, data, 4) == -EAGAIN);
    struct task_file other = {.flags = TASK_FILE_FLAG_DEV_NODE,
        .node = {.type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE, .first_cluster = STORAGE_DEV_KIND_ZERO}};
    assert(task_device_write_length(&other, UINT64_MAX) == RELIEFOS_FS_IO_SLICE_BYTES);
    clear_task_files(task);
    assert(!audio_unregister_card(card.id, 0));
    sched_task_file_release(task);
    free(task);
    puts("PASS actual OSS syscall batching: whole Doom block, bounded large request, exact samples, short/EAGAIN");
}

static void test_busy_module_unload_dispatch(void)
{
    struct task *task = calloc(1, sizeof(*task));
    assert(task);
    task->pid = task->tgid = 1399;
    descriptor_dispatch_task = task;
    descriptor_dispatch_sleep_count = 0;
    struct trap_frame frame = {.rax = LINUX_SYS_DELETE_MODULE,
        .rdi = (uintptr_t)"held_provider", .rsi = LINUX_O_NONBLOCK,
        .rip = 0x6002, .rsp = 0x8000};
    syscall_dispatch_frame(&frame);
    assert((int64_t)frame.rax == -RELIEFOS_EWOULDBLOCK);
    assert(frame.rip == 0x6002);
    assert(!descriptor_dispatch_sleep_count && !task->restart_syscall);
    descriptor_dispatch_task = NULL;
    free(task);
    puts("PASS busy delete_module returns EWOULDBLOCK to userspace without storage retry");
}

static void test_module_init_error_dispatch(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->pid=task->tgid=1398;descriptor_dispatch_task=task;
    const unsigned calls[]={LINUX_SYS_INIT_MODULE,LINUX_SYS_FINIT_MODULE};
    for(unsigned i=0;i<sizeof(calls)/sizeof(calls[0]);++i) {
        descriptor_dispatch_sleep_count=0;
        struct trap_frame frame={.rax=calls[i],.rdi=3,.rip=0x7002,.rsp=0x8000};
        syscall_dispatch_frame(&frame);
        assert((int64_t)frame.rax==-RELIEFOS_EAGAIN && frame.rip==0x7002);
        assert(!descriptor_dispatch_sleep_count && !task->restart_syscall);
    }
    descriptor_dispatch_task=NULL;free(task);
    puts("PASS init_module/finit_module final EAGAIN is returned without replaying initialization");
}

static void test_finit_module_retry_description(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->pid=task->tgid=1397;sched_task_limits(task)->nofile.rlim_cur=64;
    struct task_file *slot;
    int fd=task_allocate_fd(task,3,&slot);assert(fd==3);
    slot->flags=TASK_FILE_FLAG_DEV_NULL;slot->node.first_cluster=0x1234;
    descriptor_module_source=task_file_get(slot);assert(descriptor_module_source);
    task_file_put(descriptor_module_source); /* Keep only the descriptor's reference. */
    descriptor_dispatch_task=task;descriptor_dispatch_sleep_count=0;
    descriptor_module_retry_stage=1;
    struct trap_frame frame={.rax=LINUX_SYS_FINIT_MODULE,.rdi=(uint64_t)fd,
        .rip=0x8002,.rsp=0x9000};
    syscall_dispatch_frame(&frame);
    assert(frame.rax==LINUX_SYS_FINIT_MODULE && frame.rip==0x8000 &&
           descriptor_dispatch_sleep_count==1 && task->restart_syscall==LINUX_SYS_FINIT_MODULE+1);
    assert(task->syscall_file==descriptor_module_source && task->syscall_file->node.first_cluster==0x1234);
    frame.rip+=2; /* The resumed SYSCALL instruction advances again. */
    syscall_dispatch_frame(&frame);
    assert((int64_t)frame.rax==-RELIEFOS_EAGAIN && frame.rip==0x8002 &&
           descriptor_dispatch_sleep_count==1 && !task->restart_syscall && !task->syscall_file);
    assert(task_file_for_fd(task,fd)->node.first_cluster==0x5678);
    task_discard_file_fd(task,fd);sched_task_file_release(task);
    descriptor_module_source=NULL;descriptor_module_retry_stage=0;descriptor_dispatch_task=NULL;
    free(task);
    puts("PASS finit_module snapshot retries retain the original OFD across close/reuse and return final init EAGAIN once");
}

/** @brief Final memory EAGAIN must reach userspace rather than restart. */
static void test_mm_final_eagain_dispatch(void)
{
    struct task *task = calloc(1, sizeof(*task)); assert(task);
    task->pid = task->tgid = 1392; descriptor_dispatch_task = task;
    const uint64_t calls[] = { LINUX_SYS_MLOCK, LINUX_SYS_MLOCK2,
                               LINUX_SYS_MMAP, LINUX_SYS_MREMAP };
    descriptor_mm_final_test = true;
    for (unsigned i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i) {
        descriptor_dispatch_sleep_count = descriptor_mm_dispatch_calls = 0;
        struct trap_frame frame = {.rax = calls[i], .r10 = LINUX_MAP_ANONYMOUS,
                                   .rip = 0x7302, .rsp = 0x8000};
        syscall_dispatch_frame(&frame);
        assert(descriptor_mm_dispatch_calls == 1);
        assert((int64_t)frame.rax == -RELIEFOS_EAGAIN && frame.rip == 0x7302);
        assert(!descriptor_dispatch_sleep_count && !task->restart_syscall);
    }
    descriptor_mm_final_test = false; descriptor_dispatch_task = NULL; free(task);
    puts("PASS final memory EAGAIN returns once without syscall rewind");
}

/** @brief Retain retry state and use a real frame boundary for swap contention.
 * A modeled timer wake allows the same syscall to complete; cancellation
 * releases the admitted description before its task can exit.
 */
static void test_swap_contention_frame_dispatch(void)
{
    const uint64_t numbers[] = {LINUX_SYS_READ, LINUX_SYS_READV, LINUX_SYS_MLOCK};
    for (unsigned i = 0; i < sizeof(numbers) / sizeof(numbers[0]); ++i) {
        struct task *task = calloc(1, sizeof(*task)); assert(task);
        task->pid = task->tgid = 1390 + i; task->state = TASK_RUNNING;
        sched_task_limits(task)->nofile.rlim_cur = 64; descriptor_dispatch_task = task;
        struct task_file *file = NULL; int fd = task_allocate_fd(task, 3, &file); assert(fd == 3);
        file->flags = TASK_FILE_FLAG_DEV_NULL;
        descriptor_dispatch_sleep_count = 0; descriptor_swap_wait_stage = 1;
        struct trap_frame frame = {.rax=numbers[i], .rdi=(uint64_t)fd, .rsi=0x10000,
                                   .rdx=1, .rip=0x7602, .rsp=0x8000};
        assert(!syscall_dispatch_frame(&frame));
        assert(frame.rax == numbers[i] && frame.rip == 0x7600 &&
               descriptor_dispatch_sleep_count == 1 && task->state == TASK_BLOCKED &&
               task->restart_syscall == numbers[i] + 1);
        if (numbers[i] != LINUX_SYS_MLOCK) assert(task->syscall_file);
        task->state = TASK_RUNNING; task->wake_tick = 0; frame.rip += 2;
        syscall_dispatch_frame(&frame);
        assert(frame.rax == 7 && frame.rip == 0x7602 && !task->syscall_file && !task->restart_syscall);
        descriptor_swap_wait_stage = 0;
        task_discard_file_fd(task, fd); sched_task_file_release(task);
        descriptor_dispatch_task = NULL; free(task);
    }
    puts("PASS swap contention parks actual syscall frames, wakes and retires admission");
}

static void test_mmap_retry_description(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);task->pid=task->tgid=1393;
    sched_task_limits(task)->nofile.rlim_cur=64;descriptor_dispatch_task=task;
    struct task_file *slot=NULL;int fd=task_allocate_fd(task,7,&slot);assert(fd==7);
    slot->flags=TASK_FILE_FLAG_DEV_NULL;slot->node.first_cluster=0x1234;
    descriptor_mmap_source=task_file_get(slot);assert(descriptor_mmap_source);
    task_file_put(descriptor_mmap_source); /* Only the live descriptor owns it. */
    descriptor_mmap_retry_stage=1;
    struct trap_frame frame={.rax=LINUX_SYS_MMAP,.rdi=0x50000000,.rsi=4096,.rdx=LINUX_PROT_READ,
        .r10=LINUX_MAP_PRIVATE,.r8=(1ULL<<32)|(uint32_t)fd,.rip=0x7102,.rsp=0x8000};
    syscall_dispatch_frame(&frame);
    assert(frame.rax==LINUX_SYS_MMAP && frame.rip==0x7100 && task->syscall_fd==fd);
    assert(task->syscall_file==descriptor_mmap_source);
    frame.rip+=2;syscall_dispatch_frame(&frame);
    assert(frame.rax==0x50000000 && !task->syscall_file && !task->restart_syscall);
    /* Anonymous mappings ignore even an open numeric fd, and retire any
     * previous unrelated admission before the mapping callback. */
    assert(!task_begin_syscall_io(task,LINUX_SYS_READ,fd,0) && task->syscall_file);
    frame=(struct trap_frame){.rax=LINUX_SYS_MMAP,.rdi=0x51000000,.rsi=4096,
        .rdx=LINUX_PROT_READ,.r10=LINUX_MAP_PRIVATE|LINUX_MAP_ANONYMOUS,.r8=(uint32_t)fd,.rip=0x7202,.rsp=0x8000};
    syscall_dispatch_frame(&frame);assert(frame.rax==0x51000000 && !task->syscall_file);
    task_discard_file_fd(task,fd);sched_task_file_release(task);free(task);
    descriptor_dispatch_task=NULL;descriptor_mmap_source=NULL;descriptor_mmap_retry_stage=0;
    puts("PASS mmap admits fifth-argument OFD across metadata retry/fd reuse and ignores fd for anonymous mappings");
}

static void test_fd_metadata_retry_description(void)
{
    const uint64_t calls[]={LINUX_SYS_FSTAT,LINUX_SYS_FSTATFS,LINUX_SYS_FCHMOD,
        LINUX_SYS_FCHOWN,LINUX_SYS_FCHDIR,LINUX_SYS_FTRUNCATE,LINUX_SYS_FALLOCATE,
        LINUX_SYS_GETDENTS,LINUX_SYS_GETDENTS64,LINUX_SYS_FSYNC,LINUX_SYS_FDATASYNC,
        LINUX_SYS_SYNCFS,LINUX_SYS_LSEEK,LINUX_SYS_UTIMENSAT,LINUX_SYS_FUTIMESAT};
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->pid=task->tgid=1394;sched_task_limits(task)->nofile.rlim_cur=64;
    for(size_t i=0;i<sizeof(calls)/sizeof(calls[0]);++i) {
        struct task_file *slot=NULL;int fd=task_allocate_fd(task,3,&slot);assert(fd==3);
        slot->flags=TASK_FILE_FLAG_DEV_NULL;slot->node.first_cluster=0x1234;
        assert(!task_begin_syscall_io(task,calls[i],fd,0));
        assert(task->syscall_file && task->syscall_file->node.first_cluster==0x1234);
        task_discard_file_fd(task,fd);
        assert(task_allocate_fd(task,3,&slot)==fd);
        slot->flags=TASK_FILE_FLAG_DEV_NULL;slot->node.first_cluster=0x5678;
        assert(task_file_for_io(task,fd)->node.first_cluster==0x1234);
        task_release_syscall_file(task);
        assert(task_file_for_io(task,fd)->node.first_cluster==0x5678);
        task_discard_file_fd(task,fd);
    }
    sched_task_file_release(task);free(task);
    puts("PASS fd metadata/directory/truncate/sync/seek admission retains exact OFD across fd close/reuse");
}

static void test_standard_character_stat(void)
{
    const struct {uint32_t kind,major,minor;} devices[]={
        {STORAGE_DEV_KIND_NULL,1,3},{STORAGE_DEV_KIND_ZERO,1,5},
        {STORAGE_DEV_KIND_FULL,1,7},{STORAGE_DEV_KIND_RANDOM,1,8},
        {STORAGE_DEV_KIND_URANDOM,1,9},{STORAGE_DEV_KIND_TTY,5,0},
        {STORAGE_DEV_KIND_PTMX,5,2},{STORAGE_DEV_KIND_SERIAL,4,64},
        {STORAGE_DEV_KIND_FB0,29,0}};
    for(size_t i=0;i<sizeof(devices)/sizeof(devices[0]);++i) {
        struct storage_node node={.type=RELIEFOS_FS_TYPE_DEVICE,.flags=STORAGE_NODE_FLAG_DEV_NODE,
            .first_cluster=devices[i].kind};
        struct linux_stat_abi st={.st_mode=LINUX_S_IFCHR};
        linux_stat_device_identity(&st,&node);
        assert(st.st_rdev==((uint64_t)devices[i].major<<8|devices[i].minor));
    }
    for(unsigned type=0;type<2;++type) {
        struct storage_node native={.type=RELIEFOS_FS_TYPE_DEVICE,
            .flags=STORAGE_NODE_FLAG_TMPFS|STORAGE_NODE_FLAG_DEV_NODE|STORAGE_NODE_FLAG_RDEV,
            .first_cluster=STORAGE_DEV_KIND_NULL};
        struct linux_stat_abi st={.st_mode=type ? LINUX_S_IFBLK|0600 : LINUX_S_IFCHR|0600,
            .st_rdev=type ? (uint64_t)259<<8 | 0x12 | (uint64_t)0xabc00<<12 : 0x501};
        uint64_t expected=st.st_rdev;linux_stat_device_identity(&st,&native);assert(st.st_rdev==expected);
    }
    puts("PASS Linux devfs identities and independent native inode rdev");
}

/** @brief Publish nonidentity maps through the real captured proc controls. */
static struct user_namespace *descriptor_user_namespace(void)
{
    struct task root={.cap_effective=UINT64_MAX};
    struct user_namespace *ns=NULL;struct user_namespace_file control;uint32_t written;
    assert(!user_namespace_create(&root,&ns));
    const char *maps[]={"0 1000 8\n","0 3000 8\n"};
    for(unsigned group=0;group<2;++group) {
        assert(!user_namespace_file_open(ns,&root,group ? USER_NAMESPACE_GID_MAP :
            USER_NAMESPACE_UID_MAP,true,&control));
        assert(!user_namespace_file_write(&control,&root,0,maps[group],strlen(maps[group]),&written));
        user_namespace_file_close(&control);
    }
    return ns;
}

/** @brief Check DAC and shared anonymous inode metadata through socket FDs. */
static void test_socket_descriptor_permissions(void)
{
    struct task *task = descriptor_audio_task(1805);
    task->fsuid = 1002;
    task->fsgid = 3003;
    descriptor_socket_task = task;
    *sched_task_umask(task) = 0077;
    int fd = (int)syscall_socket_dispatch(__NR_socket, AF_UNIX, SOCK_STREAM, 0, 0, 0, 0);
    assert(fd >= 0);
    int alias = task_duplicate_file_fd(task, fd, 0, 0);
    assert(alias >= 0 && alias != fd);

    struct linux_stat_abi initial, changed;
    assert(!linux_stat_from_fd(task, fd, false, &initial));
    assert(initial.st_mode == (LINUX_S_IFSOCK | 0777) &&
           initial.st_uid == 1002 && initial.st_gid == 3003 && !initial.ctime_sec);
    descriptor_realtime = (struct linux_timespec){456, 123};
    assert(!syscall_permissions(NULL, task, LINUX_SYS_FCHMOD, alias, 02750, 0, 0, 0));
    assert(!linux_stat_from_fd(task, fd, false, &changed));
    assert(changed.st_ino == initial.st_ino && changed.st_mode == (LINUX_S_IFSOCK | 02750) &&
           changed.ctime_sec == 456 && changed.ctime_nsec == 123);

    task->fsuid = 1001;
    ++descriptor_realtime.tv_sec;
    assert(syscall_permissions(NULL, task, LINUX_SYS_FCHMOD, alias, 0600, 0, 0, 0) == -RELIEFOS_EPERM);
    assert(!linux_stat_from_fd(task, fd, false, &changed) && changed.ctime_sec == 456);
    task->user_ns = descriptor_user_namespace();
    task->cap_effective = UINT64_C(1) << CAP_FOWNER;
    task->fsgid = 3001;
    assert(!syscall_permissions(NULL, task, LINUX_SYS_FCHMODAT2, alias, (uintptr_t)"",
                                02700, LINUX_AT_EMPTY_PATH, 0));
    assert(!linux_stat_from_fd(task, fd, false, &changed) && changed.st_mode == (LINUX_S_IFSOCK | 0700));
    task->cap_effective |= UINT64_C(1) << CAP_FSETID;
    assert(!syscall_permissions(NULL, task, LINUX_SYS_FCHMOD, alias, 02700, 0, 0, 0));
    assert(!linux_stat_from_fd(task, fd, false, &changed) && changed.st_mode == (LINUX_S_IFSOCK | 02700));
    user_namespace_put(task->user_ns);
    task->user_ns = NULL;

    descriptor_realtime = (struct linux_timespec){0};
    syscall_release_task_files(task);
    sched_task_file_release(task);
    descriptor_socket_task = NULL;
    free(task);
    puts("PASS socket descriptor permissions: creation IDs, dup, owner, mapped capabilities and setgid");
}

static void test_materialized_console_permissions(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->cap_effective=UINT64_MAX;
    assert(!console_references && !task_console_materialize_stdio(task));
    struct task_file *file=task_file_for_fd(task,0);assert(file && !file->path_ref.mount);
    struct linux_stat_abi original,changed;
    assert(!linux_stat_from_fd(task,0,false,&original));
    assert(!syscall_permissions(NULL,task,LINUX_SYS_FCHMOD,0,0600,0,0,0));
    assert(!syscall_permissions(NULL,task,LINUX_SYS_FCHOWN,0,123,456,0,0));
    assert(!linux_stat_from_fd(task,0,false,&changed) && (changed.st_mode&07777)==0600 &&
        changed.st_uid==123 && changed.st_gid==456);
    task->cap_effective=0;task->fsuid=789;
    assert(syscall_permissions(NULL,task,LINUX_SYS_FCHMOD,0,0666,0,0,0)==-RELIEFOS_EPERM);
    task->cap_effective=UINT64_MAX;task->fsuid=0;
    file->flags|=TASK_FILE_FLAG_PATH;
    assert(syscall_permissions(NULL,task,LINUX_SYS_FCHMOD,0,0666,0,0,0)==-RELIEFOS_EBADF);
    file->flags&=~TASK_FILE_FLAG_PATH;
    assert(!syscall_permissions(NULL,task,LINUX_SYS_FCHOWN,0,1002,3003,0,0));
    task->user_ns=descriptor_user_namespace();task->fsuid=1002;task->fsgid=3003;
    assert(!syscall_permissions(NULL,task,LINUX_SYS_FCHOWN,0,2,3,0,0));
    assert(!linux_stat_from_fd(task,0,false,&changed) && changed.st_uid==1002 && changed.st_gid==3003);
    assert(syscall_permissions(NULL,task,LINUX_SYS_FCHOWN,0,8,3,0,0)==-RELIEFOS_EINVAL);
    user_namespace_put(task->user_ns);task->user_ns=NULL;task->fsuid=task->fsgid=0;
    assert(!syscall_permissions(NULL,task,LINUX_SYS_FCHOWN,0,original.st_uid,original.st_gid,0,0));
    assert(!syscall_permissions(NULL,task,LINUX_SYS_FCHMOD,0,original.st_mode&07777,0,0,0));
    assert(!linux_stat_from_fd(task,0,false,&changed) && changed.st_mode==original.st_mode &&
        changed.st_uid==original.st_uid && changed.st_gid==original.st_gid);
    for(int fd=0;fd<3;++fd)task_discard_file_fd(task,fd);
    assert(!console_references);free(task);
    puts("PASS materialized console OFD metadata: pathless builtin identity, DAC, O_PATH, visible updates and exact restoration");
}

static void test_finit_preflight_before_allocation(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->pid=task->tgid=1396;sched_task_limits(task)->nofile.rlim_cur=64;
    struct task_file *slot;int fd=task_allocate_fd(task,3,&slot);assert(fd==3);
    slot->flags=TASK_FILE_FLAG_DEV_NULL;descriptor_dispatch_task=task;
    const int errors[]={-RELIEFOS_EPERM,-RELIEFOS_ENOSYS,-RELIEFOS_EBADF,-RELIEFOS_EINVAL};
    for(unsigned i=0;i<sizeof(errors)/sizeof(errors[0]);++i) {
        descriptor_module_prepare_error=errors[i];fail_allocation=1;
        struct trap_frame frame={.rax=LINUX_SYS_FINIT_MODULE,.rdi=(uint64_t)fd,
            .rip=0x9002,.rsp=0xa000};
        syscall_dispatch_frame(&frame);
        assert((int64_t)frame.rax==errors[i] && frame.rip==0x9002 &&
               !task->syscall_file && !slot->description);
    }
    fail_allocation=0;descriptor_module_prepare_error=0;
    task_discard_file_fd(task,fd);sched_task_file_release(task);
    descriptor_dispatch_task=NULL;free(task);
    puts("PASS finit_module authorization/flags/descriptor errors precede OFD allocation even under OOM");
}

static void test_finit_preflight_retires_other_io(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->pid=task->tgid=1395;sched_task_limits(task)->nofile.rlim_cur=64;
    struct task_file *slot;int fd=task_allocate_fd(task,3,&slot);assert(fd==3);
    slot->flags=TASK_FILE_FLAG_DEV_NULL;slot->node.first_cluster=0x1234;
    task->syscall_file=task_file_get(slot);assert(task->syscall_file);
    task->syscall_fd=fd;task->syscall_file_number=LINUX_SYS_READ;
    task_discard_file_fd(task,fd);assert(task_allocate_fd(task,3,&slot)==fd);
    slot->flags=TASK_FILE_FLAG_DEV_NULL;slot->node.first_cluster=0x5678;
    descriptor_module_check_selection=true;descriptor_dispatch_task=task;
    struct trap_frame frame={.rax=LINUX_SYS_FINIT_MODULE,.rdi=(uint64_t)fd,
        .rip=0x9102,.rsp=0xa000};
    syscall_dispatch_frame(&frame);
    assert((int64_t)frame.rax==-RELIEFOS_EAGAIN && frame.rip==0x9102 && !task->syscall_file);
    descriptor_module_check_selection=false;descriptor_dispatch_task=NULL;
    task_discard_file_fd(task,fd);sched_task_file_release(task);free(task);
    puts("PASS finit_module retires an unrelated syscall pin before validating the reused descriptor");
}

/* One regular inode provider boundary around the actual namespace, DAC,
 * canonical OFD, open/truncate and stat dispatch implementations. */
static unsigned writer_path_pins;
static struct reliefos_permissions writer_file_permissions={0644,0,0};
static int writer_path_lookup(void *context,const struct storage_node *parent,const char *name,struct storage_node *out)
{
    (void)context;assert(parent->type==RELIEFOS_FS_TYPE_DIR);
    if(strcmp(name,"module.ko"))return -ENOENT;*out=descriptor_inode.node;return 0;
}
static int writer_path_retain(void *context,const struct storage_node *node,void **pin)
{(void)context;assert(node);++writer_path_pins;*pin=&writer_path_pins;return 0;}
static void writer_path_release(void *context,const struct storage_node *node,void *pin)
{(void)context;assert(node && pin==&writer_path_pins && writer_path_pins);--writer_path_pins;}
static bool writer_path_same(void *context,const struct storage_node *one,const struct storage_node *two)
{(void)context;return one->first_cluster==two->first_cluster && one->type==two->type;}
static int writer_path_permissions(void *context,const struct vfs_path *path,struct reliefos_permissions *value,bool write)
{
    (void)context;
    if(vfs_path_node(path)->type==RELIEFOS_FS_TYPE_DIR) {
        assert(!write);*value=(struct reliefos_permissions){0755,0,0};
    } else if(write)writer_file_permissions=*value;else *value=writer_file_permissions;
    return 0;
}
static int writer_path_truncate(void *context,struct storage_node *node,uint64_t size)
{(void)context;return storage_truncate_held_node(node,size);}
static void writer_namespace_open(struct vfs_namespace *ns,struct task *task,struct vfs_path *root)
{
    static const struct vfs_backend_ops ops={.lookup=writer_path_lookup,.retain=writer_path_retain,
        .release=writer_path_release,.same_node=writer_path_same,.permissions=writer_path_permissions,.truncate=writer_path_truncate};
    struct storage_node node={.type=RELIEFOS_FS_TYPE_DIR,.first_cluster=1};struct vfs_mount *mount=NULL;
    assert(!writer_path_pins && !vfs_mount_new(&ops,NULL,NULL,&node,&mount));
    assert(!vfs_namespace_init(ns,mount));vfs_mount_put(mount);assert(!vfs_namespace_root(ns,root));
    vfs_path_get(root,&task->fs_paths.root);vfs_path_get(root,&task->fs_paths.cwd);
}
static void writer_namespace_close(struct vfs_namespace *ns,struct task *task,struct vfs_path *root)
{
    vfs_path_put(&task->fs_paths.root);vfs_path_put(&task->fs_paths.cwd);vfs_path_put(root);
    assert(!vfs_namespace_destroy(ns) && !writer_path_pins);
}

/** @brief Resolve shared filesystem socket inodes across network scopes. */
static void test_unix_network_namespace_path(void)
{
    struct task *task = descriptor_audio_task(1804);
    struct net_namespace *first = NULL, *second = NULL;
    assert(!net_namespace_create(NULL, &first));
    assert(!net_namespace_create(NULL, &second));
    descriptor_inode = (struct storage_inode_ref){.references = 1,
        .node = {.type = RELIEFOS_FS_TYPE_SOCKET, .first_cluster = 502}};
    struct vfs_namespace ns = {0};
    struct vfs_path root = {0}, path = {0}, alias = {0};
    writer_namespace_open(&ns, task, &root);
    assert(!vfs_path_lookup(&ns, &root, &root, "module.ko", 0, &path));
    vfs_path_get(&path, &alias);
    struct unix_socket *socket = unix_alloc(task->pid, SOCK_DGRAM, first);
    assert(socket);
    socket->bound = true;
    socket->path_len = sizeof("module.ko");
    memcpy(socket->path, "module.ko", socket->path_len);
    vfs_path_get(&path, &socket->bound_inode);
    assert(unix_find_path(second, "module.ko", sizeof("module.ko"), &alias) == socket);
    assert(unix_find_path(NULL, "renamed", sizeof("renamed"), &alias) == socket);
    assert(!unix_find_path(second, "module.ko", sizeof("module.ko"), NULL));
    unix_release_handle(socket->handle);
    assert(first->references == 1 && second->references == 1);
    vfs_path_put(&alias);
    vfs_path_put(&path);
    writer_namespace_close(&ns, task, &root);
    net_namespace_put(first);
    net_namespace_put(second);
    sched_task_file_release(task);
    free(task);
    puts("PASS filesystem UNIX inode identity remains reachable across network scopes");
}

/** @brief Catch raw local chown IDs, partial mutation and changed lookup errors. */
static void test_namespace_chown(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->limits.nofile.rlim_cur=64;task->cap_effective=UINT64_MAX;
    task->fsuid=1002;task->fsgid=3003;task->user_ns=descriptor_user_namespace();
    const uint32_t group=3004;assert(!task_groups_set(task,&group,1));
    descriptor_inode=(struct storage_inode_ref){.references=1,
        .node={.type=RELIEFOS_FS_TYPE_FILE,.flags=STORAGE_NODE_FLAG_TMPFS,.first_cluster=501}};
    writer_file_permissions=(struct reliefos_permissions){06755,1002,3003};
    struct vfs_namespace ns={0};struct vfs_path root={0};writer_namespace_open(&ns,task,&root);
    uint64_t name=(uintptr_t)"/module.ko",empty=(uintptr_t)"";
    int fd=syscall_open_object(&ns,task,LINUX_AT_FDCWD,name,LINUX_O_RDONLY,0);
    int pathfd=syscall_open_object(&ns,task,LINUX_AT_FDCWD,name,LINUX_O_PATH,0);
    assert(fd>=0 && pathfd>=0);
    struct {
        uint64_t number,a0,a1,a2,a3,a4;
    } calls[]={
        {LINUX_SYS_CHOWN,name,2,4,0,0},
        {LINUX_SYS_LCHOWN,name,2,4,0,0},
        {LINUX_SYS_FCHOWNAT,LINUX_AT_FDCWD,name,2,4,0},
        {LINUX_SYS_FCHOWN,fd,2,4,0,0},
        {LINUX_SYS_FCHOWNAT,pathfd,empty,2,4,LINUX_AT_EMPTY_PATH},
    };
    for(unsigned i=0;i<sizeof(calls)/sizeof(calls[0]);++i) {
        writer_file_permissions=(struct reliefos_permissions){06755,1002,3003};
        assert(!syscall_permissions(&ns,task,calls[i].number,calls[i].a0,calls[i].a1,
            calls[i].a2,calls[i].a3,calls[i].a4));
        assert(writer_file_permissions.uid==1002 && writer_file_permissions.gid==3004 &&
            writer_file_permissions.mode==0755);
        const uint32_t invalid[][2]={{8,4},{2,8},{UINT32_MAX,8},{8,UINT32_MAX}};
        for(unsigned j=0;j<sizeof(invalid)/sizeof(invalid[0]);++j) {
            writer_file_permissions=(struct reliefos_permissions){06755,1002,3003};
            bool at=calls[i].number==LINUX_SYS_FCHOWNAT;
            assert(syscall_permissions(&ns,task,calls[i].number,calls[i].a0,
                at ? calls[i].a1 : invalid[j][0],at ? invalid[j][0] : invalid[j][1],
                at ? invalid[j][1] : 0,calls[i].a4)==-RELIEFOS_EINVAL);
            assert(writer_file_permissions.uid==1002 && writer_file_permissions.gid==3003 &&
                writer_file_permissions.mode==06755);
        }
    }
    assert(!syscall_permissions(&ns,task,LINUX_SYS_FCHOWN,fd,UINT32_MAX,4,0,0));
    assert(writer_file_permissions.uid==1002 && writer_file_permissions.gid==3004);
    assert(!syscall_permissions(&ns,task,LINUX_SYS_FCHOWN,fd,2,UINT32_MAX,0,0));
    assert(writer_file_permissions.uid==1002 && writer_file_permissions.gid==3004);
    assert(!syscall_permissions(&ns,task,LINUX_SYS_FCHOWN,fd,UINT32_MAX,UINT32_MAX,0,0));
    writer_file_permissions.uid=1007;
    assert(syscall_permissions(&ns,task,LINUX_SYS_FCHOWN,fd,2,4,0,0)==-RELIEFOS_EPERM);
    assert(writer_file_permissions.uid==1007 && writer_file_permissions.gid==3004);
    assert(syscall_permissions(&ns,task,LINUX_SYS_CHOWN,(uintptr_t)"/missing",8,8,0,0)==-RELIEFOS_ENOENT);
    assert(syscall_permissions(&ns,task,LINUX_SYS_FCHOWN,-1,8,8,0,0)==-RELIEFOS_EBADF);
    assert(syscall_permissions(&ns,task,LINUX_SYS_FCHOWN,pathfd,8,8,0,0)==-RELIEFOS_EBADF);
    assert(!vfs_path_bind_remount(&root,MS_RDONLY));
    for(unsigned i=0;i<sizeof(calls)/sizeof(calls[0]);++i) {
        bool at=calls[i].number==LINUX_SYS_FCHOWNAT;
        assert(syscall_permissions(&ns,task,calls[i].number,calls[i].a0,
            at ? calls[i].a1 : 8,8,at ? 8 : 0,calls[i].a4)==-RELIEFOS_EROFS);
    }
    assert(!vfs_path_bind_remount(&root,0));
    struct task_file *anonymous;int anonymous_fd=task_allocate_fd(task,3,&anonymous);assert(anonymous_fd>=0);
    assert(syscall_permissions(&ns,task,LINUX_SYS_FCHOWN,anonymous_fd,8,8,0,0)==-RELIEFOS_EOPNOTSUPP);
    task_discard_file_fd(task,anonymous_fd);task_discard_file_fd(task,pathfd);task_discard_file_fd(task,fd);
    writer_namespace_close(&ns,task,&root);writer_file_permissions=(struct reliefos_permissions){0644,0,0};

    descriptor_pty_permissions_enabled=true;task->pty_id=1;
    descriptor_pty_permissions=(struct reliefos_permissions){0600,1002,3003};
    sched_task_fds(task)->closed_stdio_mask=0;
    assert(!syscall_permissions(NULL,task,LINUX_SYS_FCHOWN,0,2,4,0,0));
    assert(descriptor_pty_permissions.uid==1002 && descriptor_pty_permissions.gid==3004);
    assert(syscall_permissions(NULL,task,LINUX_SYS_FCHOWN,0,8,4,0,0)==-RELIEFOS_EINVAL);
    assert(descriptor_pty_permissions.uid==1002 && descriptor_pty_permissions.gid==3004);
    descriptor_pty_permissions_enabled=false;task->pty_id=0;
    task_groups_put(task->groups);user_namespace_put(task->user_ns);
    sched_task_file_release(task);free(task);
    puts("PASS namespace chown: paths, held/O_PATH FDs, terminal ownership, sentinels, atomic rejection and lookup precedence");
}

/** @brief Let a caller detect O_PATH via F_GETFL without admitting I/O. */
static void test_path_status_flags(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->limits.nofile.rlim_cur=64;descriptor_dispatch_task=task;
    struct vfs_namespace ns={0};struct vfs_path root={0};
    writer_namespace_open(&ns,task,&root);
    const uint32_t status=LINUX_O_PATH|LINUX_O_DIRECTORY|LINUX_O_NOFOLLOW;
    const uint32_t input=status|LINUX_O_CLOEXEC|LINUX_O_RDWR|LINUX_O_TRUNC|LINUX_O_NONBLOCK;
    int fd=syscall_open_object(&ns,task,LINUX_AT_FDCWD,(uintptr_t)"/",input,0);
    assert(fd>=0 && (task_file_for_fd(task,fd)->flags&TASK_FILE_FLAG_PATH));
    assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL,fd,LINUX_F_GETFL,0,0,0,0)==status);
    assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL,fd,LINUX_F_GETFD,0,0,0,0)==LINUX_FD_CLOEXEC);
    int alias=syscall_legacy_descriptors(LINUX_SYS_FCNTL,fd,LINUX_F_DUPFD,0,0,0,0);
    assert(alias>=0 && alias!=fd && !task_fd_descriptor_flags(task,alias));
    task_discard_file_fd(task,fd);
    assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL,alias,LINUX_F_GETFL,0,0,0,0)==status);
    assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL,alias,LINUX_F_SETFL,LINUX_O_NONBLOCK,0,0,0)==-EBADF);
    assert(syscall_ioctl_resolve_fd(task,alias)==-EBADF);
    task_discard_file_fd(task,alias);

    fd=syscall_open_object(&ns,task,LINUX_AT_FDCWD,(uintptr_t)"/",LINUX_O_PATH,0);
    assert(fd>=0 && !task_fd_descriptor_flags(task,fd));
    assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL,fd,LINUX_F_GETFL,0,0,0,0)==LINUX_O_PATH);
    task_discard_file_fd(task,fd);

    const uint32_t sync_modes[] = {LINUX_O_SYNC, LINUX_O_DSYNC};
    for (size_t i = 0; i < sizeof(sync_modes) / sizeof(sync_modes[0]); ++i) {
        uint32_t file_status = LINUX_O_RDWR | LINUX_O_NOFOLLOW | sync_modes[i];
        fd = syscall_open_object(&ns, task, LINUX_AT_FDCWD, (uintptr_t)"/module.ko",
            file_status | LINUX_O_CLOEXEC | LINUX_O_NOCTTY | LINUX_O_CREAT, 0600);
        assert(fd >= 0);
        assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL, fd, LINUX_F_GETFL, 0, 0, 0, 0) == file_status);
        assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL, fd, LINUX_F_GETFD, 0, 0, 0, 0) == LINUX_FD_CLOEXEC);
        alias = task_duplicate_file_fd(task, fd, 0, 0);
        assert(alias >= 0);
        assert(!syscall_legacy_descriptors(LINUX_SYS_FCNTL, alias, LINUX_F_SETFL, LINUX_O_NONBLOCK, 0, 0, 0));
        assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL, fd, LINUX_F_GETFL, 0, 0, 0, 0) ==
            (file_status | LINUX_O_NONBLOCK));
        task_discard_file_fd(task, alias);
        task_discard_file_fd(task, fd);
    }
    writer_namespace_close(&ns,task,&root);
    sched_task_file_release(task);descriptor_dispatch_task=NULL;free(task);
    puts("PASS F_GETFL reports O_PATH and shared file status, including O_SYNC and O_DSYNC");
}

static void test_regular_inode_writer_ofd_lifetime(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    task->pid=task->tgid=1394;sched_task_limits(task)->nofile.rlim_cur=64;
    sched_task_fds(task)->closed_stdio_mask=7;
    descriptor_inode=(struct storage_inode_ref){.references=1,
        .node={.type=RELIEFOS_FS_TYPE_FILE,.flags=STORAGE_NODE_FLAG_TMPFS,.first_cluster=501}};
    struct vfs_namespace ns={0};struct vfs_path root={0};writer_namespace_open(&ns,task,&root);
    descriptor_inode_get_error=-ENOMEM;
    assert(alloc_task_fd(task,&descriptor_inode.node,LINUX_O_RDONLY,"/module.ko")==-ENOMEM);
    descriptor_inode_get_error=0;
    int reader=alloc_task_fd(task,&descriptor_inode.node,LINUX_O_RDONLY,"/module.ko");assert(reader==0);
    assert(!storage_inode_deny_write(&descriptor_inode));
    assert(alloc_task_fd(task,&descriptor_inode.node,LINUX_O_RDWR,"/module.ko")==-ETXTBSY);
    assert(descriptor_inode.references==2 && !task_file_for_fd(task,1));
    storage_inode_allow_write(&descriptor_inode);
    assert(!storage_inode_deny_write(&descriptor_inode));descriptor_truncates=0;
    assert(syscall_open_object(&ns,task,LINUX_AT_FDCWD,(uintptr_t)"/module.ko",LINUX_O_RDWR|LINUX_O_TRUNC,0)==-ETXTBSY);
    assert(!descriptor_truncates && descriptor_inode.references==2);
    storage_inode_allow_write(&descriptor_inode);
    int truncated=syscall_open_object(&ns,task,LINUX_AT_FDCWD,(uintptr_t)"/module.ko",LINUX_O_RDWR|LINUX_O_TRUNC|LINUX_O_APPEND,0);
    assert(truncated==1 && descriptor_truncates==1 && !task_file_for_fd(task,truncated)->node.size &&
           !task_file_for_fd(task,truncated)->offset);
    task_discard_file_fd(task,truncated);
    descriptor_truncate_error=-EIO;
    assert(syscall_open_object(&ns,task,LINUX_AT_FDCWD,(uintptr_t)"/module.ko",LINUX_O_RDWR|LINUX_O_TRUNC,0)==-EIO);
    descriptor_truncate_error=0;assert(descriptor_inode.references==2 && !task_file_for_fd(task,1));
    assert(!storage_inode_deny_write(&descriptor_inode));storage_inode_allow_write(&descriptor_inode);
    int writer=alloc_task_fd(task,&descriptor_inode.node,LINUX_O_RDWR,"/module.ko");assert(writer==1);
    assert(storage_inode_deny_write(&descriptor_inode)==-ETXTBSY);
    int alias=task_duplicate_file_fd(task,writer,3,0);assert(alias==3);
    struct task_file *inflight=task_file_get(task_file_for_fd(task,writer));assert(inflight);
    task_discard_file_fd(task,writer);task_discard_file_fd(task,alias);
    assert(storage_inode_deny_write(&descriptor_inode)==-ETXTBSY);
    task_file_put(inflight);
    assert(!storage_inode_deny_write(&descriptor_inode));storage_inode_allow_write(&descriptor_inode);
    task_discard_file_fd(task,reader);assert(descriptor_inode.references==1);
    writer_namespace_close(&ns,task,&root);
    sched_task_file_release(task);free(task);
    puts("PASS regular inode writer lease follows actual OFD dup/final close and in-flight I/O, with denied-open rollback");
}

static void test_nonblocking_drm_read_dispatch(void)
{
    struct task *task = calloc(1, sizeof(*task));
    assert(task);
    task->pid = task->tgid = 1400;
    sched_task_limits(task)->nofile.rlim_cur = 64;
    struct task_file *file;
    int fd = task_allocate_fd(task, 3, &file);
    assert(fd == 3);
    file->flags = TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_RDONLY |
                  RELIEFOS_O_NONBLOCK;
    file->node = (struct storage_node){.type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE,
        .first_cluster = STORAGE_DEV_KIND_DRM_CARD0};
    assert(!character_file_open(226u<<8,task,file,&file->character_file));
    descriptor_dispatch_task = task;
    descriptor_dispatch_sleep_count = 0;
    descriptor_drm_read_count = 0;
    assert(syscall_eagain_is_nonblocking_device(task, LINUX_SYS_READ, fd));
    assert(syscall_eagain_is_nonblocking_device(task, LINUX_SYS_READV, fd));
    assert(syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PREAD64, fd));
    assert(syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PREADV, fd));
    assert(syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PREADV2, fd));
    assert(!syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PWRITE64, fd));
    assert(!syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PWRITEV, fd));
    file->flags &= ~RELIEFOS_O_NONBLOCK;
    assert(!syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PREAD64, fd));
    assert(!syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PREADV, fd));
    file->flags |= RELIEFOS_O_NONBLOCK;
    file->drm_file = NULL;
    assert(!syscall_eagain_is_nonblocking_device(task, LINUX_SYS_PREAD64, fd));
    file->drm_file = (struct drm_file *)(uintptr_t)1;
    char byte;
    struct trap_frame frame = {.rax = LINUX_SYS_READ, .rdi = (uint64_t)fd,
        .rsi = (uintptr_t)&byte, .rdx = 1, .rip = 0x4002, .rsp = 0x8000};

    syscall_dispatch_frame(&frame);

    assert(descriptor_drm_read_count == 1);
    assert((int64_t)frame.rax == -RELIEFOS_EAGAIN);
    assert(frame.rip == 0x4002);
    assert(descriptor_dispatch_sleep_count == 0);
    assert(task->syscall_file == NULL);
    assert(task->proc_read_calls == 1 && !task->proc_read_chars);

    struct iovec vector = {.iov_base = &byte, .iov_len = 1};
    frame = (struct trap_frame){.rax = LINUX_SYS_READV, .rdi = (uint64_t)fd,
        .rsi = (uintptr_t)&vector, .rdx = 1, .rip = 0x5002, .rsp = 0x8000};
    syscall_dispatch_frame(&frame);
    assert(descriptor_drm_read_count == 2);
    assert(task->proc_read_calls == 2 && !task->proc_read_chars);
    assert((int64_t)frame.rax == -RELIEFOS_EAGAIN);
    assert(frame.rip == 0x5002);
    assert(descriptor_dispatch_sleep_count == 0);
    assert(task->syscall_file == NULL);

    assert(character_file_read(file->character_file,task,file,&byte,1) == -RELIEFOS_EAGAIN);
    assert(descriptor_drm_read_count == 3);
    assert(syscall_legacy_io(LINUX_SYS_PREAD64,fd,(uintptr_t)&byte,1,4096,0,0) ==
           -RELIEFOS_EAGAIN);
    assert(descriptor_drm_read_count == 4);
    assert(file->offset == 0);
    assert(syscall_legacy_io(LINUX_SYS_PREAD64,fd,(uintptr_t)&byte,1,UINT64_MAX,0,0) ==
           -RELIEFOS_EINVAL);
    assert(descriptor_drm_read_count == 4);
    assert(character_file_readv(file->character_file,task,file, &vector, 1, false, 0, 0) ==
           -RELIEFOS_EAGAIN);
    assert(descriptor_drm_read_count == 5);
    assert(character_file_readv(file->character_file,task,file, &vector, 1, true, 4096, 0) ==
           -RELIEFOS_EAGAIN);
    assert(descriptor_drm_read_count == 6);
    assert(file->offset == 0);
    assert(character_file_readv(file->character_file,task,file, &vector, 1, false, UINT64_MAX, 0) ==
           -RELIEFOS_EAGAIN);
    assert(descriptor_drm_read_count == 7);
    assert(character_file_readv(file->character_file,task,file, &vector, 1, true, 4096, 1) ==
           -RELIEFOS_EAGAIN);
    assert(descriptor_drm_read_count == 8);
    assert(character_file_readv(file->character_file,task,file, &vector, 1, true, 4096, 2) ==
           -RELIEFOS_EOPNOTSUPP);
    assert(character_file_readv(file->character_file,task,file, &vector, 0, true, UINT64_MAX, 0) ==
           -RELIEFOS_EINVAL);
    assert(character_file_readv(file->character_file,task,file, &vector, 0, false, UINT64_MAX, 1) == 0);
    assert(file->offset == 0);
    assert(descriptor_drm_read_count == 8);

    file->offset = 37;
    for (uint64_t whence = 0; whence <= 4; ++whence)
        assert(character_file_seek(file->character_file,file,987,(uint32_t)whence) == 37);
    assert(character_file_seek(file->character_file,file,0,5) == -RELIEFOS_EINVAL);
    assert(character_file_seek(file->character_file,file,0,UINT32_MAX) == -RELIEFOS_EINVAL);
    assert(file->offset == 37);
    task_discard_file_fd(task, fd);
    descriptor_dispatch_task = NULL;
    free(task);
    puts("PASS production syscall frame returns nonblocking DRM read/readv EAGAIN without retry sleep; positional DRM EAGAIN classification is scoped by syscall number");
}

/* mode 0 imports then dup/closes; modes 1/2 truncate by control capacity/fd
 * limit; mode 3 exits with queued rights. Each checks the actual last release. */
static void test_audio_scm_rights(int control, unsigned mode)
{
    struct audio_test_card card = {0};
    if (control) {
        struct audio_card_ops ops = audio_test_ops;
        ops.control_count = descriptor_control_count;
        ops.control_info = descriptor_control_info;
        ops.control_read = descriptor_control_read;
        ops.control_write = descriptor_control_write;
        struct audio_card_identity identity = {.id = "scm", .name = "scm-test"};
        assert(audio_register_card_owned(&identity, &ops, &card, 0x7b, &card.id) == 0);
    } else audio_test_card_init(&card);
    struct task *sender = descriptor_audio_task(1200), *receiver = descriptor_audio_task(1201);
    struct task *observer = control ? descriptor_audio_task(1202) : NULL;
    int audio_fd = descriptor_audio_open(sender, card.id, control);
    struct task_file *independent = NULL;
    struct snd_ctl_elem_id id = {.numid = 1, .iface = SNDRV_CTL_ELEM_IFACE_MIXER};
    struct snd_ctl_elem_value value = {.id = id, .value.integer.value = {30}};
    if (control) {
        independent = task_file_for_fd(observer, descriptor_audio_open(observer, card.id, 1));
        assert(audio_control_ioctl(sender, task_file_for_fd(sender, audio_fd),
                                    SNDRV_CTL_IOCTL_ELEM_LOCK, (uintptr_t)&id) == 0);
        int subscribe = 1;
        assert(audio_alsa_control_ioctl(task_file_for_fd(sender, audio_fd)->audio_control_file,
            SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &subscribe) == 0);
    }
    int send_fd, receive_fd;
    descriptor_socket_pair(sender, receiver, &send_fd, &receive_fd);
    union { struct cmsghdr alignment; uint8_t bytes[CMSG_SPACE(sizeof(int))]; } ancillary = {0};
    struct cmsghdr *header = (struct cmsghdr *)ancillary.bytes;
    *header = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof(int)),
        .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
    memcpy(ancillary.bytes + CMSG_LEN(0), &audio_fd, sizeof(audio_fd));
    uint8_t byte = 0x65;
    struct iovec vector = {.iov_base = &byte, .iov_len = 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = ancillary.bytes, .msg_controllen = sizeof(ancillary.bytes)};
    struct socket_message_result result = {0};
    descriptor_socket_task = sender;
    fail_allocation = 1;
    assert(task_socket_message(sender, task_file_for_fd(sender, send_fd), (uintptr_t)&message,
        MSG_DONTWAIT | MSG_NOSIGNAL, false, false, &result) == -ENOMEM);
    fail_allocation = 0;
    assert(!task_file_for_fd(sender, audio_fd)->description);
    assert(task_socket_message(sender, task_file_for_fd(sender, send_fd), (uintptr_t)&message,
        MSG_DONTWAIT | MSG_NOSIGNAL, false, false, &result) == 1);
    struct task_file *held = task_file_for_fd(sender, audio_fd);
    assert(held->references == 2 && held->scm_references == 1);
    clear_task_file(task_descriptor_for_fd(sender, audio_fd));
    assert(held->references == 1 && held->scm_references == 1);
    if (control) {
        assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == -EPERM);
        audio_control_changed(card.id, 0);
    } else assert(card.close_count == 0 && audio_unregister_card(card.id, 0) == -EBUSY);
    descriptor_socket_task = receiver;
    if (mode == 3) {
        clear_task_files(receiver);
    } else {
        memset(&ancillary, 0, sizeof(ancillary));
        byte = 0;
        message = (struct msghdr){.msg_iov = &vector, .msg_iovlen = 1,
            .msg_control = ancillary.bytes, .msg_controllen = mode == 1 ? 0 : sizeof(ancillary.bytes)};
        if (mode == 2) receiver->limits.nofile.rlim_cur = 4;
        assert(task_socket_message(receiver, task_file_for_fd(receiver, receive_fd), (uintptr_t)&message,
            MSG_DONTWAIT | MSG_CMSG_CLOEXEC, true, false, &result) == 1);
        assert(byte == 0x65);
        if (mode) {
            assert(message.msg_flags & MSG_CTRUNC);
            assert(message.msg_controllen == 0 && !task_file_for_fd(receiver, 4));
        } else {
            assert(!(message.msg_flags & MSG_CTRUNC));
            assert(header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS);
            int received;
            memcpy(&received, ancillary.bytes + CMSG_LEN(0), sizeof(received));
            assert(received == 4 && task_file_for_fd(receiver, received) == held);
            assert(held->references == 1 && !held->scm_references);
            assert(task_fd_descriptor_flags(receiver, received) == RELIEFOS_FD_CLOEXEC);
            assert(task_duplicate_file_fd(receiver, received, 0, 0) == 5);
            if (control) {
                struct snd_ctl_event event;
                assert(audio_control_read_file(held->audio_control_file, &event, sizeof(event)) == sizeof(event));
                assert(event.data.elem.id.numid == 1 && event.data.elem.mask == 1);
                assert(audio_alsa_control_ioctl(held->audio_control_file, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == 0);
            } else {
                uint8_t samples[4] = {0};
                assert(audio_device_write(NULL, held, samples, sizeof(samples)) == sizeof(samples));
            }
            clear_task_file(task_descriptor_for_fd(receiver, received));
            assert(held->references == 1);
            if (control)
                assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == -EPERM);
            else assert(card.close_count == 0);
            clear_task_file(task_descriptor_for_fd(receiver, 5));
        }
    }
    if (control) {
        assert(audio_alsa_control_ioctl(independent->audio_control_file, SNDRV_CTL_IOCTL_ELEM_WRITE, &value) == 0);
        clear_task_files(observer); sched_task_file_release(observer); free(observer);
    } else assert(card.close_count == 1);
    clear_task_files(sender); clear_task_files(receiver);
    sched_task_file_release(sender); sched_task_file_release(receiver);
    free(sender); free(receiver);
    descriptor_socket_task = NULL;
    assert(audio_unregister_card(card.id, 0) == 0);
    assert(!unix_sockets);
    printf("PASS actual SCM_RIGHTS %s: %s\n", control ? "control" : "PCM",
        mode == 0 ? "queue survives sender close, CLOEXEC import, shared state, final dup close" :
        mode == 1 ? "missing control buffer discards queued reference" :
        mode == 2 ? "RLIMIT import rollback discards queued reference" : "receiver exit drains queued reference");
}

static void test_flock_promotion(void)
{
    for (unsigned type = RELIEFOS_FLOCK_SH; type <= RELIEFOS_FLOCK_EX; ++type) {
        struct task_file source = {.used = 1, .flock_type = type};
        struct task_file duplicate = {0};
        struct reliefos_flock_entry *entry = &reliefos_flocks[0];
        *entry = (struct reliefos_flock_entry){.used = 1, .type = type};
        kernel_wait_queue_init(&entry->waiters);
        if (type == RELIEFOS_FLOCK_EX) entry->owner = &source;
        else { entry->shared_count = 1; entry->shared_owners[0] = &source; }
        fail_allocation = 1;
        assert(task_file_reference(&duplicate, &source) == -RELIEFOS_ENOMEM);
        assert(!source.description && !duplicate.used);
        assert((type == RELIEFOS_FLOCK_EX ? entry->owner : entry->shared_owners[0]) == &source);
        fail_allocation = 0;
        assert(task_file_reference(&duplicate, &source) == 0);
        assert((type == RELIEFOS_FLOCK_EX ? entry->owner : entry->shared_owners[0]) == source.description);
        clear_task_file(&source);
        assert(entry->used);
        clear_task_file(&duplicate);
        assert(!entry->used);
    }
    puts("PASS flock owner promotion: exclusive/shared, ENOMEM rollback and final close");
}

/** @brief Exercise device-node flock admission and console OFD lifetime through real descriptors. */
static void test_console_flock(void)
{
    const uint32_t access_modes[] = {RELIEFOS_O_RDONLY, RELIEFOS_O_WRONLY, RELIEFOS_O_RDWR};
    const struct storage_node console = {
        .type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE,
        .first_cluster = STORAGE_DEV_KIND_CONSOLE,
        .volume_id = STORAGE_VOLUME_ROOT,
    };
    struct storage_node null_device = console;
    null_device.first_cluster = STORAGE_DEV_KIND_NULL;

    for (unsigned i = 0; i < sizeof(access_modes) / sizeof(access_modes[0]); ++i) {
        struct task *task = calloc(1, sizeof(*task));
        assert(task);
        task->limits.nofile.rlim_cur = 64;
        descriptor_dispatch_task = task;
        int owner = alloc_task_fd(task, &console,
            TASK_FILE_FLAG_DEV_NODE | access_modes[i] | LINUX_O_NOCTTY, "/dev/console");
        int contender = alloc_task_fd(task, &console,
            TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_RDONLY, "/dev/console");
        int independent = alloc_task_fd(task, &null_device,
            TASK_FILE_FLAG_DEV_NODE | TASK_FILE_FLAG_DEV_NULL | RELIEFOS_O_RDONLY, "/dev/null");
        int path_only = alloc_task_fd(task, &console,
            TASK_FILE_FLAG_DEV_NODE | TASK_FILE_FLAG_PATH, "/dev/console");
        int anonymous = syscall_eventfd_create(0, 0);
        assert(owner >= 0 && contender >= 0 && independent >= 0 && path_only >= 0 &&
               anonymous >= 0);
        assert(syscall_flock(anonymous, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -RELIEFOS_EBADF);

        int64_t result = syscall_legacy_descriptors(LINUX_SYS_FLOCK, owner,
            RELIEFOS_FLOCK_EX, 0, 0, 0, 0);
        if (result != 0)
            fprintf(stderr, "FAIL console flock access=%u returned %lld, expected 0\n",
                    access_modes[i], (long long)result);
        assert(result == 0);
        assert(syscall_flock(contender, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -RELIEFOS_EWOULDBLOCK);
        assert(syscall_flock(contender, RELIEFOS_FLOCK_SH | RELIEFOS_FLOCK_NB) == -RELIEFOS_EWOULDBLOCK);
        assert(syscall_flock(independent, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == 0);
        assert(syscall_flock(path_only, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -RELIEFOS_EBADF);
        assert(syscall_flock(path_only, RELIEFOS_FLOCK_SH | RELIEFOS_FLOCK_NB) == -RELIEFOS_EBADF);
        assert(syscall_flock(path_only, RELIEFOS_FLOCK_UN) == -RELIEFOS_EBADF);
        assert(syscall_flock(UINT32_MAX, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -RELIEFOS_EBADF);

        int duplicate = task_duplicate_file_fd(task, owner, 0, 0);
        assert(duplicate >= 0);
        task_discard_file_fd(task, owner);
        assert(syscall_flock(contender, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -RELIEFOS_EWOULDBLOCK);
        assert(syscall_flock(duplicate, RELIEFOS_FLOCK_UN) == 0);
        assert(syscall_flock(contender, RELIEFOS_FLOCK_SH | RELIEFOS_FLOCK_NB) == 0);
        assert(syscall_flock(duplicate, RELIEFOS_FLOCK_SH | RELIEFOS_FLOCK_NB) == 0);
        task_discard_file_fd(task, duplicate);
        assert(syscall_flock(contender, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == 0);
        task_discard_file_fd(task, contender);
        int reopened = alloc_task_fd(task, &console,
            TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_RDONLY, "/dev/console");
        assert(reopened >= 0);
        assert(syscall_flock(reopened, RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == 0);

        descriptor_dispatch_task = NULL;
        syscall_release_task_files(task);
        free(task);
        assert(console_references == 0);
    }
    puts("PASS console flock: read/write access, independent opens/devices, shared locks, dup/final close and O_PATH/anonymous EBADF");
}

/** @brief Expose two console-device inodes and one alias in a fixture filesystem. */
static int flock_device_lookup(void *context, const struct storage_node *parent,
                               const char *name, struct storage_node *out)
{
    (void)context;
    assert(parent->type == RELIEFOS_FS_TYPE_DIR);
    if (strcmp(name, "console") && strcmp(name, "alias") && strcmp(name, "other"))
        return -ENOENT;
    *out = (struct storage_node){
        .type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE | STORAGE_NODE_FLAG_RDEV,
        .first_cluster = strcmp(name, "other") ? 71 : 72,
    };
    return 0;
}

/** @brief Keep device locks on actual inodes across aliases and distinct mounts. */
static void test_device_flock_identity(void)
{
    static const struct vfs_backend_ops ops = {
        .lookup = flock_device_lookup, .retain = writer_path_retain,
        .release = writer_path_release, .same_node = writer_path_same,
    };
    struct storage_node root_node = {.type = RELIEFOS_FS_TYPE_DIR, .first_cluster = 1};
    struct storage_node console = {
        .type = RELIEFOS_FS_TYPE_DEVICE, .flags = STORAGE_NODE_FLAG_DEV_NODE,
        .first_cluster = STORAGE_DEV_KIND_CONSOLE, .volume_id = STORAGE_VOLUME_ROOT,
    };
    int contexts[2] = {0};
    struct vfs_mount *mounts[3] = {0};
    struct vfs_path roots[3] = {0};
    assert(!vfs_mount_new(&ops, &contexts[0], NULL, &root_node, &mounts[0]));
    assert(!vfs_mount_detached_root(mounts[0], &roots[0]));
    assert(!vfs_mount_clone_root(&roots[0], &mounts[1]));
    assert(!vfs_mount_detached_root(mounts[1], &roots[1]));
    assert(!vfs_mount_new(&ops, &contexts[1], NULL, &root_node, &mounts[2]));
    assert(!vfs_mount_detached_root(mounts[2], &roots[2]));
    struct task *task = calloc(1, sizeof(*task));
    assert(task);
    task->limits.nofile.rlim_cur = 64;
    descriptor_dispatch_task = task;
    const char *names[] = {"console", "alias", "other", "console", "console"};
    const unsigned mount_indices[] = {0, 0, 0, 1, 2};
    int fds[5];
    for (unsigned i = 0; i < 5; ++i) {
        struct vfs_path path = {0};
        assert(!vfs_path_lookup_child(&roots[mount_indices[i]], names[i], &path));
        fds[i] = alloc_task_fd(task, &console, TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_RDWR,
                              "/diagnostic-console");
        assert(fds[i] >= 0);
        task_file_bind_path(task_file_for_fd(task, fds[i]), &path);
        vfs_path_put(&path);
    }
    assert(!syscall_flock(fds[0], RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB));
    assert(syscall_flock(fds[1], RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -EWOULDBLOCK);
    assert(syscall_flock(fds[3], RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -EWOULDBLOCK);
    assert(!syscall_flock(fds[2], RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB));
    assert(!syscall_flock(fds[4], RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB));
    task_discard_file_fd(task, fds[0]);
    assert(!syscall_flock(fds[1], RELIEFOS_FLOCK_SH | RELIEFOS_FLOCK_NB));
    assert(syscall_flock(fds[3], RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB) == -EWOULDBLOCK);
    task_discard_file_fd(task, fds[1]);
    assert(!syscall_flock(fds[3], RELIEFOS_FLOCK_EX | RELIEFOS_FLOCK_NB));
    syscall_release_task_files(task);
    descriptor_dispatch_task = NULL;
    free(task);
    for (unsigned i = 3; i > 0; --i) {
        vfs_path_put(&roots[i - 1]);
        vfs_mount_put(mounts[i - 1]);
    }
    assert(!console_references && !writer_path_pins);
    puts("PASS device flock identity: inode aliases, bind identity, separate mknod and filesystem instances");
}

struct descriptor_record_lock {
    int16_t type, whence;
    int32_t padding;
    int64_t start, length;
    int32_t pid, trailing_padding;
};

/** @brief Socket identity must admit POSIX/OFD locks and survive descriptor reuse. */
static void test_socket_record_locks(void)
{
    extern struct task *current_task[];
    const unsigned commands[] = {LINUX_F_SETLKW, LINUX_F_OFD_SETLKW};
    for (unsigned mode = 0; mode < 2; ++mode) {
        struct task *parent = calloc(1, sizeof(*parent));
        struct task *child = calloc(1, sizeof(*child));
        assert(parent && child);
        parent->pid = parent->tgid = 1390;
        child->pid = child->tgid = 1391;
        parent->limits.nofile.rlim_cur = child->limits.nofile.rlim_cur = 32;
        /* Scalar socket descriptors isolate locking from transport protocols. */
        const uint64_t identities[] = {0x100000010000002aULL, 0x100000010000002aULL,
                                     0x100000020000002aULL, 0x100000010000002bULL};
        for (unsigned i = 0; i < 4; ++i) {
            struct task_file *file;
            assert(task_allocate_fd(parent, 3, &file) == (int)i + 3);
            file->flags = TASK_FILE_FLAG_SOCKET | RELIEFOS_O_RDWR;
            file->socket_ino = identities[i];
            file->node.type = RELIEFOS_FS_TYPE_SOCKET;
        }
        current_task[0] = descriptor_dispatch_task = parent;
        struct descriptor_record_lock lock = {.type = LINUX_F_WRLCK, .length = 1};
        int64_t result = syscall_legacy_descriptors(LINUX_SYS_FCNTL, 3, commands[mode],
                                                   (uintptr_t)&lock, 0, 0, 0);
        if (result)
            fprintf(stderr, "FAIL socket fcntl command=%u returned %lld, expected 0\n",
                    commands[mode], (long long)result);
        assert(result == 0);
        /* Socket SEEK_END is based on zero and must avoid storage refresh. */
        lock.whence = 2;
        assert(!syscall_record_lock(3, commands[mode], (uintptr_t)&lock));
        lock.whence = 0;
        int alias = task_duplicate_file_fd(parent, 3, 7, 0);
        assert(alias == 7);
        child->fd_table = parent->fd_table;
        child->fd_table.lock_owner = 0;
        assert(!syscall_clone_task_files(parent, child));
        current_task[0] = descriptor_dispatch_task = child;
        const unsigned set = mode ? LINUX_F_OFD_SETLK : LINUX_F_SETLK;
        assert(syscall_record_lock(4, set, (uintptr_t)&lock) == -RELIEFOS_EAGAIN);
        struct descriptor_record_lock query = lock;
        assert(!syscall_record_lock(4, mode ? LINUX_F_OFD_GETLK : LINUX_F_GETLK,
                                    (uintptr_t)&query));
        assert(query.type == LINUX_F_WRLCK && query.pid == (mode ? -1 : 1390));
        assert(!syscall_record_lock(5, set, (uintptr_t)&lock));
        assert(!syscall_record_lock(6, set, (uintptr_t)&lock));
        struct task_file *path;
        assert(task_allocate_fd(child, 8, &path) == 8);
        path->flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_PATH | RELIEFOS_O_RDWR;
        path->socket_ino = identities[0];
        path->node.type = RELIEFOS_FS_TYPE_SOCKET;
        assert(syscall_record_lock(8, set, (uintptr_t)&lock) == -RELIEFOS_EBADF);
        task_discard_file_fd(child, 8);
        current_task[0] = descriptor_dispatch_task = parent;
        /* POSIX close drops this task's lock even while another alias remains. */
        task_discard_file_fd(parent, alias);
        current_task[0] = descriptor_dispatch_task = child;
        assert(syscall_record_lock(4, set, (uintptr_t)&lock) ==
               (mode ? -RELIEFOS_EAGAIN : 0));
        if (!mode) {
            lock.type = LINUX_F_UNLCK;
            assert(!syscall_record_lock(4, set, (uintptr_t)&lock));
            lock.type = LINUX_F_WRLCK;
        }
        current_task[0] = descriptor_dispatch_task = parent;
        task_discard_file_fd(parent, 3);
        struct task_file *reused;
        assert(task_allocate_fd(parent, 3, &reused) == 3);
        reused->flags = TASK_FILE_FLAG_SOCKET | RELIEFOS_O_RDWR;
        reused->socket_ino = 0x100000030000002aULL;
        reused->node.type = RELIEFOS_FS_TYPE_SOCKET;
        assert(!syscall_record_lock(3, set, (uintptr_t)&lock));
        task_discard_file_fd(parent, 3);
        current_task[0] = descriptor_dispatch_task = child;
        if (mode) {
            assert(syscall_record_lock(4, set, (uintptr_t)&lock) == -RELIEFOS_EAGAIN);
            task_discard_file_fd(child, 3);
            assert(syscall_record_lock(4, set, (uintptr_t)&lock) == -RELIEFOS_EAGAIN);
            task_discard_file_fd(child, alias);
        }
        assert(!syscall_record_lock(4, set, (uintptr_t)&lock));
        clear_task_files(parent);
        clear_task_files(child);
        sched_task_file_release(parent);
        sched_task_file_release(child);
        current_task[0] = descriptor_dispatch_task = NULL;
        free(parent);
        free(child);
    }
    puts("PASS socket record locks: POSIX/OFD, full inode identity, task conflict, dup/fork/close, O_PATH and FD reuse");
}

/** @brief Exercise OFD locks through actual fcntl, dup/fork and final cleanup. */
static void test_ofd_record_lock_lifetime(void)
{
    extern struct task *current_task[];
    struct task *parent = calloc(1, sizeof(*parent)), *child = calloc(1, sizeof(*child));
    assert(parent && child);
    parent->pid = parent->tgid = 1388;
    child->pid = child->tgid = 1389;
    parent->limits.nofile.rlim_cur = child->limits.nofile.rlim_cur = 32;
    descriptor_dispatch_task = parent;
    current_task[0] = parent;
    struct task_file *source, *observer;
    int fd = task_allocate_fd(parent, 3, &source);
    int other = task_allocate_fd(parent, 3, &observer);
    assert(fd == 3 && other == 4);
    source->flags = observer->flags = RELIEFOS_O_RDWR;
    source->node = observer->node = (struct storage_node){
        .type = RELIEFOS_FS_TYPE_FILE, .volume_id = 1, .first_cluster = 8801};
    struct descriptor_record_lock lock = {.type = LINUX_F_WRLCK, .start = 10, .length = 20};
    assert(!syscall_legacy_descriptors(LINUX_SYS_FCNTL, fd, LINUX_F_OFD_SETLK,
                                     (uintptr_t)&lock, 0, 0, 0));
    fail_allocation = 1;
    assert(task_duplicate_file_fd(parent, fd, 5, 0) == -RELIEFOS_ENOMEM);
    fail_allocation = 0;
    assert(!source->description && source->record_lock_owner);
    int alias = task_duplicate_file_fd(parent, fd, 5, 0);
    assert(alias == 5 && source->description);
    struct task_file *held = task_file_get(source);
    assert(held && held->record_lock_owner);
    child->fd_table = parent->fd_table;
    assert(!syscall_clone_task_files(parent, child));
    assert(!syscall_legacy_descriptors(LINUX_SYS_CLOSE, fd, 0, 0, 0, 0, 0));
    assert(task_allocate_fd(parent, 3, &source) == fd);
    source->flags = RELIEFOS_O_RDWR;
    source->node = observer->node;
    ++source->node.first_cluster;
    assert(!syscall_legacy_descriptors(LINUX_SYS_CLOSE, fd, 0, 0, 0, 0, 0));
    assert(!syscall_legacy_descriptors(LINUX_SYS_FCNTL, alias, LINUX_F_OFD_SETLK,
                                     (uintptr_t)&lock, 0, 0, 0));

    descriptor_dispatch_sleep_count = 0;
    struct trap_frame frame = {.rax = LINUX_SYS_FCNTL, .rdi = other,
        .rsi = (1ULL << 32) | LINUX_F_OFD_SETLK, .rdx = (uintptr_t)&lock,
        .rip = 0x7002, .rsp = 0x8000};
    syscall_dispatch_frame(&frame);
    assert((int64_t)frame.rax == -RELIEFOS_EAGAIN && frame.rip == 0x7002);
    assert(!parent->syscall_file && !parent->restart_syscall && !descriptor_dispatch_sleep_count);
    assert(!syscall_legacy_descriptors(LINUX_SYS_CLOSE, alias, 0, 0, 0, 0, 0));
    clear_task_files(child);
    assert(!syscall_legacy_descriptors(LINUX_SYS_FCNTL, other, LINUX_F_OFD_GETLK,
                                     (uintptr_t)&lock, 0, 0, 0));
    assert(lock.type == LINUX_F_WRLCK && lock.pid == -1);
    task_file_put(held);
    lock.pid = 0;
    assert(!syscall_legacy_descriptors(LINUX_SYS_FCNTL, other, LINUX_F_OFD_GETLK,
                                     (uintptr_t)&lock, 0, 0, 0));
    assert(lock.type == LINUX_F_UNLCK);
    clear_task_files(parent);
    sched_task_file_release(parent);
    sched_task_file_release(child);
    current_task[0] = descriptor_dispatch_task = NULL;
    free(parent);
    free(child);
    puts("PASS OFD lock lifetime: inline promotion, dup/fork, unrelated close, FD reuse, retained reference, final release and nonblocking fcntl frame");
}

/** @brief Keep a blocked lock operation on its original OFD across fd reuse. */
static void test_record_lock_retry_description(void)
{
    extern struct task *current_task[];
    struct task *owner = calloc(1, sizeof(*owner)), *waiter = calloc(1, sizeof(*waiter));
    assert(owner && waiter);
    owner->pid = owner->tgid = 1386;
    waiter->pid = waiter->tgid = 1387;
    owner->limits.nofile.rlim_cur = waiter->limits.nofile.rlim_cur = 32;
    struct task_file *source, *waiting;
    assert(task_allocate_fd(owner, 3, &source) == 3);
    assert(task_allocate_fd(waiter, 3, &waiting) == 3);
    source->flags = waiting->flags = RELIEFOS_O_RDWR;
    source->node = waiting->node = (struct storage_node){
        .type = RELIEFOS_FS_TYPE_FILE, .volume_id = 1, .first_cluster = 8802};
    fail_allocation = 1;
    assert(!task_begin_syscall_io(waiter, LINUX_SYS_FCNTL, 3, LINUX_F_GETFD));
    assert(!waiter->syscall_file);
    assert(task_begin_syscall_io(waiter, LINUX_SYS_FCNTL, 3, LINUX_F_OFD_SETLKW) == -RELIEFOS_ENOMEM);
    assert(!waiter->syscall_file && !waiting->description);
    fail_allocation = 0;
    const unsigned commands[] = {LINUX_F_GETLK, LINUX_F_SETLK, LINUX_F_SETLKW,
        LINUX_F_OFD_GETLK, LINUX_F_OFD_SETLK, LINUX_F_OFD_SETLKW};
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        assert(!task_begin_syscall_io(waiter, LINUX_SYS_FCNTL, 3, commands[i]));
        assert(waiter->syscall_file == task_file_for_fd(waiter, 3));
        task_release_syscall_file(waiter);
    }
    struct descriptor_record_lock lock = {.type = LINUX_F_WRLCK, .length = 1};
    current_task[0] = descriptor_dispatch_task = owner;
    assert(!syscall_record_lock(3, LINUX_F_OFD_SETLK, (uintptr_t)&lock));
    current_task[0] = descriptor_dispatch_task = waiter;
    assert(!task_begin_syscall_io(waiter, LINUX_SYS_FCNTL, 3, LINUX_F_OFD_SETLKW));
    assert(syscall_record_lock(3, LINUX_F_OFD_SETLKW, (uintptr_t)&lock) == KERNEL_SYSCALL_BLOCKED);
    struct task_file *held = waiter->syscall_file;
    assert(waiter->waiting_queue);
    assert(!syscall_legacy_descriptors(LINUX_SYS_CLOSE, 3, 0, 0, 0, 0, 0));
    assert(task_allocate_fd(waiter, 3, &waiting) == 3);
    waiting->flags = RELIEFOS_O_RDWR;
    waiting->node = source->node;
    ++waiting->node.first_cluster;
    current_task[0] = descriptor_dispatch_task = owner;
    lock.type = LINUX_F_UNLCK;
    assert(!syscall_record_lock(3, LINUX_F_OFD_SETLK, (uintptr_t)&lock));
    current_task[0] = descriptor_dispatch_task = waiter;
    lock.type = LINUX_F_WRLCK;
    assert(!task_begin_syscall_io(waiter, LINUX_SYS_FCNTL, 3, LINUX_F_OFD_SETLKW));
    assert(task_file_for_io(waiter, 3) == held && held->node.first_cluster == 8802);
    assert(!syscall_record_lock(3, LINUX_F_OFD_SETLKW, (uintptr_t)&lock));
    assert(!waiter->waiting_queue && !waiting->record_lock_owner);
    current_task[0] = descriptor_dispatch_task = owner;
    assert(syscall_record_lock(3, LINUX_F_OFD_SETLK, (uintptr_t)&lock) == -RELIEFOS_EAGAIN);
    task_release_syscall_file(waiter);
    assert(!syscall_record_lock(3, LINUX_F_OFD_SETLK, (uintptr_t)&lock));
    clear_task_files(owner);
    clear_task_files(waiter);
    sched_task_file_release(owner);
    sched_task_file_release(waiter);
    current_task[0] = descriptor_dispatch_task = NULL;
    free(owner);
    free(waiter);
    puts("PASS record-lock admission: six commands, OOM rollback, GETFD, blocked close/reuse and final pinned release");
}

static void test_pty_descriptions(void)
{
    struct task *parent = calloc(1, sizeof(*parent)), *child = calloc(1, sizeof(*child));
    assert(parent && child);
    parent->limits.nofile.rlim_cur = child->limits.nofile.rlim_cur = 1024;
    fail_allocation = 1;
    assert(task_pty_endpoint_fd(parent, 7, TASK_PTY_ENDPOINT_SLAVE, RELIEFOS_O_RDWR) == -RELIEFOS_ENOMEM);
    assert(!pty_references && !task_pty_fd_for_fd(parent, 3));
    fail_allocation = 0;
    int fd = task_pty_endpoint_fd(parent, 7, TASK_PTY_ENDPOINT_SLAVE, RELIEFOS_O_RDWR | RELIEFOS_O_CLOEXEC);
    assert(fd == 3 && pty_references == 1);
    struct task_pty_fd *source = task_pty_fd_for_fd(parent, fd);
    int duplicate = task_pty_duplicate_fd(parent, fd, 0, 0);
    assert(duplicate == 4 && source->description->references == 2 && pty_references == 1);
    source->description->status_flags |= RELIEFOS_O_NONBLOCK;
    assert(task_pty_status(task_pty_fd_for_fd(parent, duplicate)) & RELIEFOS_O_NONBLOCK);
    assert(task_fd_descriptor_flags(parent, fd) == RELIEFOS_FD_CLOEXEC &&
           task_fd_descriptor_flags(parent, duplicate) == 0);
    child->fd_table = parent->fd_table;
    assert(syscall_clone_task_files(parent, child) == 0);
    assert(source->description->references == 4);
    struct task_pty_fd queued;
    assert(task_pty_export_fd(parent, fd, &queued) == 0 && source->description->references == 5);
    task_pty_release_entry(source);
    task_pty_release_entry(task_pty_fd_for_fd(parent, duplicate));
    task_pty_release_entry(task_pty_fd_for_fd(child, fd));
    task_pty_release_entry(task_pty_fd_for_fd(child, duplicate));
    sched_task_pty_release(parent);
    sched_task_pty_release(child);
    assert(queued.description->references == 1 && pty_references == 1);
    fd = task_pty_import_fd(parent, &queued, RELIEFOS_FD_CLOEXEC);
    assert(fd == 3 && queued.description->references == 2);
    task_pty_release_entry(&queued);
    source = task_pty_fd_for_fd(parent, fd);
    parent->syscall_pty = *source;
    ++source->description->references;
    parent->syscall_fd = fd;
    assert(task_pty_dup2_fd(parent, fd, 1) == 1 && parent->pty_id == 0);
    task_pty_release_entry(source);
    task_pty_release_entry(task_pty_fd_for_fd(parent, 1));
    assert(parent->syscall_pty.description->references == 1 && pty_references == 1);
    assert(task_pty_for_io(parent, fd) == &parent->syscall_pty);
    task_release_syscall_file(parent);
    assert(!pty_references && !parent->syscall_pty.used);
    fd = task_pty_endpoint_fd(parent, 7, TASK_PTY_ENDPOINT_SLAVE, RELIEFOS_O_RDWR);
    assert(fd >= 0);
    struct task_fd_table_state *shared = kernel_malloc(sizeof(*shared));
    assert(shared);
    clear_task_files(child);
    sched_task_pty_release(child);
    *shared = parent->fd_table;
    shared->references = 2;
    parent->shared_files = child->shared_files = shared;
    fail_allocation = 1;
    assert(syscall_unshare_task_files(parent) == -RELIEFOS_ENOMEM);
    assert(parent->shared_files == shared && shared->references == 2);
    fail_allocation = 0;
    assert(syscall_unshare_task_files(parent) == 0);
    source = task_pty_fd_for_fd(parent, fd);
    assert(parent->shared_files != shared && shared->references == 1);
    assert(source != task_pty_fd_for_fd(child, fd) && source->description->references == 2);
    source->description->status_flags |= RELIEFOS_O_APPEND;
    assert(task_pty_status(task_pty_fd_for_fd(child, fd)) & RELIEFOS_O_APPEND);
    task_pty_release_entry(source);
    task_pty_release_entry(task_pty_fd_for_fd(child, fd));
    assert(!pty_references);
    clear_task_files(parent);
    clear_task_files(child);
    sched_task_pty_release(parent);
    sched_task_pty_release(child);
    kernel_free(parent->shared_files);
    kernel_free(shared);
    free(parent);
    free(child);
}

static void test_pty_endpoint_path_full_id_range(void)
{
    uint32_t pty_id = 0;
    assert(task_pty_endpoint_path("/dev/pts/65536", &pty_id) == 1 &&
           pty_id == 65536u);
    assert(task_pty_endpoint_path("/dev/pts/2147483647", &pty_id) == 1 &&
           pty_id == 0x7fffffffu);
    assert(task_pty_endpoint_path("/dev/pts/65537", &pty_id) == 0);
    assert(task_pty_endpoint_path("/dev/pts/2147483648", &pty_id) == 0);
    assert(task_pty_endpoint_path("/dev/pts/9999999999999999999999999",
                                  &pty_id) == 0);
    assert(task_pty_endpoint_path("/dev/pts/65536x", &pty_id) == 0);
    puts("PASS PTY endpoint path parser accepts active IDs through INT32_MAX safely");
}

static void test_pty_alias_capacity(void)
{
    struct task *owner = calloc(1, sizeof(*owner));
    struct task *child = calloc(1, sizeof(*child));
    struct task *receiver = calloc(1, sizeof(*receiver));
    assert(owner && child && receiver);
    owner->limits.nofile.rlim_cur = receiver->limits.nofile.rlim_cur = 128;
    child->limits.nofile.rlim_cur = 128;

    int descriptors[20];
    for (unsigned i = 0; i < 16; ++i) {
        descriptors[i] = task_pty_endpoint_fd(owner, 7,
            TASK_PTY_ENDPOINT_SLAVE, RELIEFOS_O_RDWR);
        assert(descriptors[i] == (int)(i + 3));
        assert(task_pty_fd_for_fd(owner, descriptors[i]));
    }
    fail_allocation = 1;
    assert(task_pty_endpoint_fd(owner, 7, TASK_PTY_ENDPOINT_SLAVE,
                                RELIEFOS_O_RDWR) == -RELIEFOS_ENOMEM);
    assert(sched_task_pty_capacity(owner) == 16 && pty_references == 16);
    fail_allocation = 0;

    /* dup2 forces alias-vector growth while its source pointer is borrowed. */
    assert(task_pty_dup2_fd(owner, descriptors[0], 64) == 64);
    assert(task_pty_fd_for_fd(owner, descriptors[0])->description ==
           task_pty_fd_for_fd(owner, 64)->description);
    int plain_dup = task_pty_duplicate_fd(owner, descriptors[0], 65, 0);
    assert(plain_dup == 65);
    assert(task_pty_fd_for_fd(owner, plain_dup)->description ==
           task_pty_fd_for_fd(owner, descriptors[0])->description);
    for (unsigned i = 16; i < 20; ++i) {
        descriptors[i] = task_pty_endpoint_fd(owner, 7,
            TASK_PTY_ENDPOINT_SLAVE, RELIEFOS_O_RDWR);
        assert(descriptors[i] == (int)(i + 3));
    }
    assert(sched_task_pty_capacity(owner) >= 21);

    /* The real close syscall releases a high alias and a later endpoint open
     * reuses both its descriptor number and its empty backing-vector slot. */
    descriptor_dispatch_task = owner;
    unsigned references_before_close = pty_references;
    int closed_fd = descriptors[5];
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, (uint64_t)closed_fd,
                                      0, 0, 0, 0, 0) == 0);
    assert(!task_pty_fd_for_fd(owner, closed_fd));
    assert(pty_references + 1 == references_before_close);
    descriptors[5] = task_pty_endpoint_fd(owner, 7,
        TASK_PTY_ENDPOINT_SLAVE, RELIEFOS_O_RDWR);
    assert(descriptors[5] == closed_fd && pty_references == references_before_close);
    descriptor_dispatch_task = NULL;

    /* Materialize inherited streams before forcing the child's first vector
     * allocation to fail. No parent reference may be lost or duplicated. */
    owner->pty_id = 7;
    assert(task_pty_materialize_stdio(owner) == 0);
    unsigned references_before_clone = pty_references;
    child->fd_table = owner->fd_table;
    fail_allocation = 1;
    assert(syscall_clone_task_files(owner, child) == -RELIEFOS_ENOMEM);
    fail_allocation = 0;
    assert(pty_references == references_before_clone);
    assert(child->fd_table.pty_fds == NULL && child->fd_table.pty_fd_count == 0);
    sched_task_pty_release(child);

    /* A forked descriptor table has independent vector storage and references. */
    child->fd_table = owner->fd_table;
    assert(syscall_clone_task_files(owner, child) == 0);
    assert(sched_task_pty_capacity(child) >= 21);
    assert(task_pty_fd_for_fd(child, descriptors[0])->description ==
           task_pty_fd_for_fd(owner, descriptors[0])->description);

    /* Export/import exercises the SCM_RIGHTS lifetime path while both task
     * tables grow independently. */
    struct task_pty_fd transfers[20] = {{0}};
    for (unsigned i = 0; i < 20; ++i)
        assert(task_pty_export_fd(owner, descriptors[i], &transfers[i]) == 0);
    for (unsigned i = 0; i < 20; ++i)
        assert(task_pty_import_fd(receiver, &transfers[i], 0) == (int)(i + 3));
    assert(sched_task_pty_capacity(receiver) >= 20);
    /* New aliases still obey RLIMIT_NOFILE even after the backing vector has
     * grown beyond its initial storage. */
    owner->limits.nofile.rlim_cur = 65;
    assert(task_pty_duplicate_fd(owner, descriptors[0], 65, 0) ==
           -RELIEFOS_EINVAL);
    assert(task_pty_dup2_fd(owner, descriptors[0], 65) == -RELIEFOS_EBADF);
    owner->limits.nofile.rlim_cur = 128;

    clear_task_files(owner);
    clear_task_files(child);
    clear_task_files(receiver);
    sched_task_pty_release(owner);
    sched_task_pty_release(child);
    sched_task_pty_release(receiver);
    for (unsigned i = 0; i < 20; ++i) task_pty_release_entry(&transfers[i]);
    assert(!pty_references);
    assert(!console_references);
    free(owner); free(child); free(receiver);
    puts("PASS PTY alias vector growth, dup2, SCM_RIGHTS import/export and RLIMIT_NOFILE");
}

static void test_epoll_open_file_description_lifetime(void)
{
    struct task *task = calloc(1, sizeof(*task));
    struct task_file *target;
    struct epoll_event event;
    struct epoll_event ready[4] = {{0}};
    int64_t result;
    assert(task);
    task->limits.nofile.rlim_cur = 128;
    descriptor_dispatch_task = task;

    int original = task_allocate_fd(task, 3, &target);
    assert(original == 3);
    target->node.type = RELIEFOS_FS_TYPE_FILE;
    target->flags = RELIEFOS_O_RDWR;
    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    assert(epoll);
    int epfd = task_allocate_fd(task, 4, &target);
    assert(epfd == 4);
    target->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    target->aux = (uint64_t)(uintptr_t)epoll;
    assert(syscall_legacy_descriptors(LINUX_SYS_FCNTL,epfd,LINUX_F_GETFL,0,0,0,0)==LINUX_O_RDWR);
    int duplicate = task_duplicate_file_fd(task, original, 5, 0);
    assert(duplicate == 5 && task_file_for_fd(task, duplicate) == task_file_for_fd(task, original));

    event = (struct epoll_event){.events = EPOLLIN, .data = UINT64_C(0x11)};
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, original,
                             (uint64_t)(uintptr_t)&event) == 0);
    event.data = UINT64_C(0x22);
    /* Linux keys registrations by descriptor number and open-file description. */
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, duplicate,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 2);

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, original, 0, 0, 0, 0, 0) == 0);
    /* The first registration must keep probing the retained OFD through dup. */
    result = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0);
    if (result != 2) {
        fprintf(stderr, "FAIL: epoll lost OFD watch after closing original fd: %lld events\n",
                (long long)result);
        abort();
    }

    int reused = task_allocate_fd(task, original, &target);
    assert(reused == original && target);
    target->node.type = RELIEFOS_FS_TYPE_FILE;
    target->flags = RELIEFOS_O_RDWR;
    event = (struct epoll_event){.events = EPOLLIN, .data = UINT64_C(0x33)};
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, reused,
                             (uint64_t)(uintptr_t)&event) == 0);
    result = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0);
    assert(result == 3);
    uint32_t payloads = 0;
    for (int64_t i = 0; i < result; ++i) {
        if (ready[i].data == UINT64_C(0x11)) payloads |= 1u;
        if (ready[i].data == UINT64_C(0x22)) payloads |= 2u;
        if (ready[i].data == UINT64_C(0x33)) payloads |= 4u;
    }
    assert(payloads == 7u);

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, duplicate, 0, 0, 0, 0, 0) == 0);
    result = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0);
    assert(result == 1 && ready[0].data == UINT64_C(0x33));
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_DEL, reused, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, reused, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, epfd, 0, 0, 0, 0, 0) == 0);
    descriptor_dispatch_task = NULL;
    syscall_release_task_files(task);
    free(task);
    puts("PASS epoll OFD lifetime across dup, close, final release, and fd reuse");
}

static void test_epoll_eventfd_dup_readiness(void)
{
    struct task *task = calloc(1, sizeof(*task));
    struct task_file *file;
    struct epoll_event event;
    struct epoll_event ready[4] = {{0}};
    uint64_t increment = 1;
    assert(task);
    task->limits.nofile.rlim_cur = 128;
    descriptor_dispatch_task = task;

    int original = task_allocate_fd(task, 0, &file);
    assert(original == 3);
    file->flags = TASK_FILE_FLAG_EVENTFD | RELIEFOS_O_RDWR;
    int duplicate = task_duplicate_file_fd(task, original, 0, 0);
    assert(duplicate == 4);
    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    assert(epoll);
    int epfd = task_allocate_fd(task, 5, &file);
    assert(epfd == 5);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)epoll;

    event = (struct epoll_event){.events = EPOLLIN | EPOLLET, .data = UINT64_C(0x11)};
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, original,
                             (uint64_t)(uintptr_t)&event) == 0);
    event.data = UINT64_C(0x22);
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, duplicate,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, original, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);
    int reused = task_allocate_fd(task, original, &file);
    assert(reused == original);
    file->flags = TASK_FILE_FLAG_EVENTFD | RELIEFOS_O_RDWR;
    event = (struct epoll_event){.events = EPOLLIN, .data = UINT64_C(0x33)};
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, reused,
                             (uint64_t)(uintptr_t)&event) == 0);

    assert(syscall_io_write(duplicate, (uint64_t)(uintptr_t)&increment,
                            sizeof(increment)) == (int64_t)sizeof(increment));
    int64_t count = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0);
    if (count != 2) {
        fprintf(stderr, "FAIL: readiness on surviving dup returned %lld epoll events\n",
                (long long)count);
        abort();
    }
    uint32_t payloads = 0;
    for (int64_t i = 0; i < count; ++i) {
        if (ready[i].data == UINT64_C(0x11)) payloads |= 1u;
        if (ready[i].data == UINT64_C(0x22)) payloads |= 2u;
    }
    assert(payloads == 3u);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);
    assert(syscall_io_write(duplicate, (uint64_t)(uintptr_t)&increment,
                            sizeof(increment)) == (int64_t)sizeof(increment));
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 2);

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, duplicate, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);
    assert(syscall_io_write(reused, (uint64_t)(uintptr_t)&increment,
                            sizeof(increment)) == (int64_t)sizeof(increment));
    count = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0);
    assert(count == 1 && ready[0].data == UINT64_C(0x33));
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, reused, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, epfd, 0, 0, 0, 0, 0) == 0);
    descriptor_dispatch_task = NULL;
    syscall_release_task_files(task);
    free(task);
    puts("PASS epoll eventfd edges follow a dup OFD across original close and fd reuse");
}

static void test_epoll_clone_description_lifetime(void)
{
    struct task *parent = descriptor_audio_task(1500);
    struct task *child = descriptor_audio_task(1501);
    struct task_file *file;
    struct epoll_event event = {.events = EPOLLIN, .data = UINT64_C(0x41)};
    struct epoll_event ready[2] = {{0}};
    uint64_t increment = 1;
    descriptor_dispatch_task = parent;

    int watched = task_allocate_fd(parent, 0, &file);
    assert(watched == 3);
    file->flags = TASK_FILE_FLAG_EVENTFD | RELIEFOS_O_RDWR;
    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    assert(epoll);
    int epfd = task_allocate_fd(parent, 4, &file);
    assert(epfd == 4);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)epoll;
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, watched,
                             (uint64_t)(uintptr_t)&event) == 0);

    /* Match clone.c's private-table copy before it retains descriptor refs. */
    child->fd_table = parent->fd_table;
    assert(syscall_clone_task_files(parent, child) == 0);
    assert(task_file_for_fd(parent, watched)->description ==
           task_file_for_fd(child, watched)->description);
    assert(task_file_for_fd(parent, epfd)->description ==
           task_file_for_fd(child, epfd)->description);

    descriptor_dispatch_task = parent;
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, watched, 0, 0, 0, 0, 0) == 0);
    descriptor_dispatch_task = child;
    assert(syscall_io_write(watched, (uint64_t)(uintptr_t)&increment,
                            sizeof(increment)) == (int64_t)sizeof(increment));
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 1);
    assert(ready[0].data == UINT64_C(0x41));

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, watched, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 0);
    descriptor_dispatch_task = parent;
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, epfd, 0, 0, 0, 0, 0) == 0);
    descriptor_dispatch_task = child;
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, epfd, 0, 0, 0, 0, 0) == 0);

    descriptor_dispatch_task = NULL;
    syscall_release_task_files(parent);
    syscall_release_task_files(child);
    free(parent);
    free(child);
    puts("PASS epoll weak OFD watch survives private fork-table references");
}

static void test_epoll_pty_description_lifetime(void)
{
    struct task *task = calloc(1, sizeof(*task));
    struct task_file *file;
    struct epoll_event event, ready[4] = {{0}};
    assert(task);
    task->limits.nofile.rlim_cur = 128;
    descriptor_dispatch_task = task;
    descriptor_pty_input_available = 0;

    int original = task_pty_endpoint_fd(task, 7, TASK_PTY_ENDPOINT_SLAVE,
                                        RELIEFOS_O_RDWR);
    assert(original == 3);
    int duplicate = task_pty_duplicate_fd(task, original, 0, 0);
    assert(duplicate == 4);
    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    assert(epoll);
    int epfd = task_allocate_fd(task, 5, &file);
    assert(epfd == 5);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)epoll;

    event = (struct epoll_event){.events = EPOLLIN, .data = UINT64_C(0x81)};
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, original,
                             (uint64_t)(uintptr_t)&event) == 0);
    event.data = UINT64_C(0x82);
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, duplicate,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);

    descriptor_pty_input_available = 1;
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, original, 0, 0, 0, 0, 0) == 0);
    int64_t count = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0);
    if (count != 2) {
        fprintf(stderr, "FAIL: epoll lost PTY OFD watches after closing original alias: %lld events\n",
                (long long)count);
        abort();
    }
    uint32_t payloads = 0;
    for (int64_t i = 0; i < count; ++i) {
        if (ready[i].data == UINT64_C(0x81)) payloads |= 1u;
        if (ready[i].data == UINT64_C(0x82)) payloads |= 2u;
    }
    assert(payloads == 3u);

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, duplicate, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);
    int reused = task_pty_endpoint_fd(task, 7, TASK_PTY_ENDPOINT_SLAVE,
                                      RELIEFOS_O_RDWR);
    assert(reused == original);
    event.data = UINT64_C(0x83);
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, reused,
                             (uint64_t)(uintptr_t)&event) == 0);
    count = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0);
    assert(count == 1 && ready[0].data == UINT64_C(0x83));
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, reused, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 4, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, epfd, 0, 0, 0, 0, 0) == 0);
    descriptor_pty_input_available = 0;
    descriptor_dispatch_task = NULL;
    syscall_release_task_files(task);
    free(task);
    puts("PASS epoll PTY OFD watch survives dup close and detaches on final release/reuse");
}

static void test_epoll_zero_mask_hup_and_oneshot_rearm(void)
{
    struct task *task = calloc(1, sizeof(*task));
    struct task_file *file;
    struct epoll_event event = {.data = UINT64_C(0x91)};
    struct epoll_event ready[2] = {{0}};
    int sockets[2] = {-1, -1};
    assert(task);
    task->limits.nofile.rlim_cur = 128;
    descriptor_dispatch_task = task;
    descriptor_socket_task = task;
    int64_t result = syscall_socket_dispatch(__NR_socketpair, AF_UNIX,
        SOCK_STREAM, 0, (uint64_t)(uintptr_t)sockets, 0, 0);
    assert(result == 0 && sockets[0] == 3 && sockets[1] == 4);

    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    assert(epoll);
    int epfd = task_allocate_fd(task, 5, &file);
    assert(epfd == 5);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)epoll;
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, sockets[0],
                             (uint64_t)(uintptr_t)&event) == 0);

    /* Closing the peer publishes unconditional HUP through production poll. */
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, sockets[1], 0, 0, 0, 0, 0) == 0);
    result = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0);
    if (result != 1 || ready[0].events != EPOLLHUP ||
        ready[0].data != UINT64_C(0x91)) {
        fprintf(stderr,
                "FAIL: zero-mask epoll watch missed peer-close HUP (events=%lld mask=0x%x)\n",
                (long long)result, result > 0 ? ready[0].events : 0);
        abort();
    }
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_DEL, sockets[0], 0) == 0);

    event.events = EPOLLONESHOT;
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, sockets[0],
                             (uint64_t)(uintptr_t)&event) == 0);
    result = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0);
    assert(result == 1 && ready[0].events == EPOLLHUP &&
           ready[0].data == UINT64_C(0x91));
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 0);

    /* MOD with no readiness bits is still a rearm for unconditional HUP. */
    event.events = 0;
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_MOD, sockets[0],
                             (uint64_t)(uintptr_t)&event) == 0);
    result = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0);
    assert(result == 1 && ready[0].events == EPOLLHUP &&
           ready[0].data == UINT64_C(0x91));

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, sockets[0], 0, 0, 0, 0, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, epfd, 0, 0, 0, 0, 0) == 0);
    descriptor_socket_task = NULL;
    descriptor_dispatch_task = NULL;
    syscall_release_task_files(task);
    free(task);
    puts("PASS epoll zero-mask HUP and oneshot MOD rearm");
}

static void test_epoll_scm_rights_watch_lifetime(void)
{
    struct task *sender = descriptor_audio_task(1400);
    struct task *receiver = descriptor_audio_task(1401);
    struct task_file *event_file, *epoll_file;
    struct epoll_event event, ready[2] = {{0}};
    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    struct socket_message_result result = {0};
    union { struct cmsghdr alignment; uint8_t bytes[CMSG_SPACE(sizeof(int))]; } ancillary = {0};
    struct cmsghdr *header = (struct cmsghdr *)ancillary.bytes;
    uint8_t byte = 0x7a;
    uint64_t increment = 1;
    struct iovec vector = {.iov_base = &byte, .iov_len = sizeof(byte)};
    struct msghdr message;
    int send_fd, receive_fd;
    assert(sender && receiver && epoll);
    descriptor_dispatch_task = sender;

    int watched = task_allocate_fd(sender, 0, &event_file);
    assert(watched == 3);
    event_file->flags = TASK_FILE_FLAG_EVENTFD | RELIEFOS_O_RDWR;
    descriptor_socket_pair(sender, receiver, &send_fd, &receive_fd);
    int epfd = task_allocate_fd(sender, 5, &epoll_file);
    assert(send_fd == 4 && receive_fd == 3 && epfd == 5);
    epoll_file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    epoll_file->aux = (uint64_t)(uintptr_t)epoll;

    event = (struct epoll_event){.events = EPOLLIN, .data = UINT64_C(0x51)};
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, watched,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 0);

    *header = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof(int)),
        .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
    memcpy(ancillary.bytes + CMSG_LEN(0), &watched, sizeof(watched));
    message = (struct msghdr){.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = ancillary.bytes, .msg_controllen = sizeof(ancillary.bytes)};
    descriptor_dispatch_task = sender;
    descriptor_socket_task = sender;
    assert(task_socket_message(sender, task_file_for_fd(sender, send_fd),
        (uintptr_t)&message, MSG_DONTWAIT | MSG_NOSIGNAL, false, false, &result) == 1);
    struct task_file *canonical = task_file_for_fd(sender, watched);
    assert(canonical && canonical->scm_references == 1);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, watched, 0, 0, 0, 0, 0) == 0);
    assert(!task_file_for_fd(sender, watched));

    memset(&ancillary, 0, sizeof(ancillary));
    byte = 0;
    message = (struct msghdr){.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = ancillary.bytes, .msg_controllen = sizeof(ancillary.bytes)};
    descriptor_dispatch_task = receiver;
    descriptor_socket_task = receiver;
    assert(task_socket_message(receiver, task_file_for_fd(receiver, receive_fd),
        (uintptr_t)&message, MSG_DONTWAIT, true, false, &result) == 1);
    int received = -1;
    memcpy(&received, ancillary.bytes + CMSG_LEN(0), sizeof(received));
    assert(received == 4 && task_file_for_fd(receiver, received) == canonical);
    assert(syscall_io_write(received, (uint64_t)(uintptr_t)&increment,
                            sizeof(increment)) == (int64_t)sizeof(increment));

    descriptor_dispatch_task = sender;
    int64_t count = syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0);
    if (count != 1 || ready[0].data != UINT64_C(0x51)) {
        fprintf(stderr, "FAIL: epoll watch did not survive queued SCM_RIGHTS transfer (events=%lld)\n",
                (long long)count);
        abort();
    }
    descriptor_dispatch_task = receiver;
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, received, 0, 0, 0, 0, 0) == 0);
    descriptor_dispatch_task = sender;
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 0);

    descriptor_dispatch_task = NULL;
    descriptor_socket_task = NULL;
    clear_task_files(sender);
    clear_task_files(receiver);
    sched_task_file_release(sender);
    sched_task_file_release(receiver);
    free(sender);
    free(receiver);
    assert(!unix_sockets);
    puts("PASS epoll weak OFD watch follows queued and imported SCM_RIGHTS lifetime");
}

static void test_epoll_fd_poll_readiness(void)
{
    struct task *task = calloc(1, sizeof(*task));
    struct task_file *file;
    struct epoll_event event = {
        .events = EPOLLIN | EPOLLET | EPOLLONESHOT,
        .data = UINT64_C(0x7a),
    };
    struct epoll_event ready[2] = {{0}};
    struct pollfd descriptor = {.events = POLLIN};
    uint64_t increment = 1;
    assert(task);
    task->limits.nofile.rlim_cur = 64;
    descriptor_dispatch_task = task;

    int watched = task_allocate_fd(task, 0, &file);
    assert(watched == 3);
    file->flags = TASK_FILE_FLAG_EVENTFD | RELIEFOS_O_RDWR;
    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    assert(epoll);
    int epfd = task_allocate_fd(task, 4, &file);
    assert(epfd == 4);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)epoll;

    descriptor.fd = epfd;
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 0);
    assert(descriptor.revents == 0);
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, watched,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 0);
    assert(descriptor.revents == 0);

    assert(syscall_io_write(watched, (uint64_t)(uintptr_t)&increment,
                            sizeof(increment)) == (int64_t)sizeof(increment));
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 1);
    assert(descriptor.revents & POLLIN);
    /* Polling an epoll fd is a peek: it cannot consume ET or ONESHOT state. */
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 1);
    assert(descriptor.revents & POLLIN);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 1);
    assert(ready[0].data == UINT64_C(0x7a));
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 0);

    /* MOD rearms the still-readable target; a poll peek preserves that event. */
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_MOD, watched,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 1);
    assert(descriptor.revents & POLLIN);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 1);

    struct task_epoll *outer = calloc(1, sizeof(*outer));
    assert(outer);
    int outerfd = task_allocate_fd(task, 5, &file);
    assert(outerfd == 5);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)outer;
    event.events = EPOLLIN;
    event.data = UINT64_C(0x7b);
    assert(syscall_epoll_ctl(outerfd, EPOLL_CTL_ADD, epfd,
                             (uint64_t)(uintptr_t)&event) == 0);
    descriptor.fd = outerfd;
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 0);
    event.events = EPOLLIN | EPOLLET | EPOLLONESHOT;
    event.data = UINT64_C(0x7a);
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_MOD, watched,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 1);
    assert(descriptor.revents & POLLIN);
    assert(syscall_epoll_wait(outerfd, (uint64_t)(uintptr_t)ready, 2, 0) == 1);
    assert(ready[0].data == UINT64_C(0x7b));
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 1);
    assert(ready[0].data == UINT64_C(0x7a));
    assert(syscall_poll((uint64_t)(uintptr_t)&descriptor, 1, 0) == 0);

    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, watched, 0, 0, 0, 0, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, outerfd, 0, 0, 0, 0, 0) == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, epfd, 0, 0, 0, 0, 0) == 0);
    descriptor_dispatch_task = NULL;
    syscall_release_task_files(task);
    free(task);
    puts("PASS epoll fd poll peeks armed readiness across nested epoll instances");
}

static void test_epoll_inflight_and_nested_cycle(void)
{
    struct task *task = calloc(1, sizeof(*task));
    struct task_file *file;
    struct epoll_event event = {.events = EPOLLIN, .data = UINT64_C(0x61)};
    struct epoll_event ready[2] = {{0}};
    assert(task);
    task->limits.nofile.rlim_cur = 64;
    descriptor_dispatch_task = task;

    int watched = task_allocate_fd(task, 0, &file);
    assert(watched == 3);
    file->flags = TASK_FILE_FLAG_EVENTFD | RELIEFOS_O_RDWR;
    file->aux = 1;
    struct task_epoll *epoll = calloc(1, sizeof(*epoll));
    assert(epoll);
    int epfd = task_allocate_fd(task, 4, &file);
    assert(epfd == 4);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)epoll;
    assert(syscall_epoll_ctl(epfd, EPOLL_CTL_ADD, watched,
                             (uint64_t)(uintptr_t)&event) == 0);
    assert(task_begin_syscall_io(task, LINUX_SYS_READ, watched, 0) == 0);
    assert(task->syscall_file == task_file_for_fd(task, watched));
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, watched, 0, 0, 0, 0, 0) == 0);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 1);
    task_release_syscall_file(task);
    assert(syscall_epoll_wait(epfd, (uint64_t)(uintptr_t)ready, 2, 0) == 0);

    int first = task_allocate_fd(task, 3, &file);
    assert(first == 3);
    struct task_epoll *first_state = calloc(1, sizeof(*first_state));
    assert(first_state);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)first_state;
    int second = task_allocate_fd(task, 5, &file);
    assert(second == 5);
    struct task_epoll *second_state = calloc(1, sizeof(*second_state));
    assert(second_state);
    file->flags = TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR;
    file->aux = (uint64_t)(uintptr_t)second_state;
    event.data = UINT64_C(0x71);
    assert(syscall_epoll_ctl(first, EPOLL_CTL_ADD, second,
                             (uint64_t)(uintptr_t)&event) == 0);
    event.data = UINT64_C(0x72);
    assert(syscall_epoll_ctl(second, EPOLL_CTL_ADD, first,
                             (uint64_t)(uintptr_t)&event) == -ELOOP);
    struct task_file *first_description = task_file_for_fd(task, first);
    struct task_file *second_description = task_file_for_fd(task, second);
    assert(first_description && second_description);
    assert(!first_description->epoll_watches && second_description->epoll_watches);
    assert(first_state->entries == 1 && second_state->entries == 0);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, first, 0, 0, 0, 0, 0) == 0);
    assert(second_state->entries == 0 && !second_state->parents &&
           !second_description->epoll_watches);
    assert(syscall_legacy_descriptors(LINUX_SYS_CLOSE, second, 0, 0, 0, 0, 0) == 0);

    descriptor_dispatch_task = NULL;
    syscall_release_task_files(task);
    free(task);
    puts("PASS epoll watches follow in-flight OFDs and reject cycles without leaving registrations");
}

static void test_console_descriptions(void)
{
    struct task *parent = calloc(1, sizeof(*parent)), *child = calloc(1, sizeof(*child));
    assert(parent && child);
    parent->limits.nofile.rlim_cur = child->limits.nofile.rlim_cur = 64;
    assert(task_pty_materialize_stdio(parent) == 0);
    assert(console_references == 1);
    assert(task_file_for_fd(parent, 0) && task_file_for_fd(parent, 1) && task_file_for_fd(parent, 2));
    assert(task_device_is(task_file_for_fd(parent, 0), STORAGE_DEV_KIND_CONSOLE));
    assert(task_file_for_fd(parent, 0) == task_file_for_fd(parent, 1));
    assert(task_file_for_fd(parent, 1) == task_file_for_fd(parent, 2));
    assert((task_file_for_fd(parent, 1)->flags & RELIEFOS_O_ACCMODE) == RELIEFOS_O_RDWR);
    assert(task_file_for_fd(parent, 1)->aux == 1);
    assert(!strcmp(task_file_for_fd(parent, 1)->path, "/dev/console"));
    assert(!parent->controlling_pty_id && !parent->pty_id);
    descriptor_active_vt = 2;
    assert(task_pty_materialize_stdio(parent) == 0);
    assert(task_file_for_fd(parent, 1)->aux == 1);
    assert(task_console_materialize_stdio(child) == 0);
    assert(task_file_for_fd(child, 0)->aux == 2);
    clear_task_files(child);
    descriptor_active_vt = 1;
    assert(task_fd_set_descriptor_flags(parent, 2, RELIEFOS_FD_CLOEXEC) == 0);
    child->fd_table = parent->fd_table;
    assert(syscall_clone_task_files(parent, child) == 0);
    assert(task_file_for_fd(parent, 1) == task_file_for_fd(child, 1));
    int copy = task_duplicate_file_fd(child, 1, 0, 0);
    assert(copy == 3);
    task_file_for_fd(child, copy)->flags |= RELIEFOS_O_NONBLOCK;
    assert(task_file_for_fd(parent, 1)->flags & RELIEFOS_O_NONBLOCK);
    assert(task_file_for_fd(parent, 0)->flags & RELIEFOS_O_NONBLOCK);
    assert(task_file_for_fd(parent, 2)->flags & RELIEFOS_O_NONBLOCK);
    assert(task_fd_descriptor_flags(child, 2) == RELIEFOS_FD_CLOEXEC);
    task_discard_file_fd(child, 1);
    assert(task_pty_materialize_stdio(child) == 0 && !task_file_for_fd(child, 1));
    assert(task_file_for_fd(parent, 1));
    clear_task_files(child);
    clear_task_files(parent);
    assert(console_references == 0);
    fail_allocation = 1;
    assert(task_console_materialize_stdio(parent) == -RELIEFOS_ENOMEM);
    assert(!task_file_for_fd(parent, 0) && !task_file_for_fd(parent, 2));
    fail_allocation = 0;
    parent->closed_stdio_mask = 1u;
    parent->stdio_files[1] = (struct task_file){.used = 1,
        .flags = TASK_FILE_FLAG_DEV_NODE | RELIEFOS_O_WRONLY,
        .node = {.type = RELIEFOS_FS_TYPE_DEVICE, .flags = STORAGE_NODE_FLAG_DEV_NODE,
                 .first_cluster = STORAGE_DEV_KIND_NULL}};
    assert(task_console_materialize_stdio(parent) == 0);
    assert(!task_file_for_fd(parent, 0));
    assert(task_device_is(task_file_for_fd(parent, 1), STORAGE_DEV_KIND_NULL));
    assert(task_device_is(task_file_for_fd(parent, 2), STORAGE_DEV_KIND_CONSOLE));
    clear_task_files(parent);
    free(child);
    free(parent);
    puts("PASS boot console descriptors share one terminal, preserve redirection and survive VT switches");
}

static unsigned descriptor_path_pins;
static unsigned descriptor_open_states,descriptor_open_closes;
static int descriptor_path_open(void *context,const struct storage_node *node,uint32_t flags,void **state)
{
    (void)context;(void)flags;assert(node->type==RELIEFOS_FS_TYPE_DIR);
    *state=kernel_malloc(1);if(!*state)return -ENOMEM;++descriptor_open_states;return 0;
}
static int descriptor_path_open_read(void *context,const struct storage_node *node,void *state,
                                        uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read,uint64_t mount_flags)
{(void)context;(void)node;(void)state;(void)offset;(void)buffer;(void)capacity;(void)mount_flags;*read=0;return 0;}
static void descriptor_path_close(void *context,const struct storage_node *node,void *state)
{
    (void)context;assert(node->type==RELIEFOS_FS_TYPE_DIR && state && descriptor_path_pins && descriptor_open_states);
    --descriptor_open_states;++descriptor_open_closes;kernel_free(state);
}
static int descriptor_path_lookup(void *context,const struct storage_node *parent,
                                  const char *name,struct storage_node *out)
{ (void)context;(void)parent;(void)name;(void)out;return -RELIEFOS_ENOENT; }
static int descriptor_path_retain(void *context,const struct storage_node *node,void **pin)
{ (void)context;assert(node->type==RELIEFOS_FS_TYPE_DIR);++descriptor_path_pins;*pin=&descriptor_path_pins;return 0; }
static void descriptor_path_release(void *context,const struct storage_node *node,void *pin)
{ (void)context;(void)node;assert(pin==&descriptor_path_pins && descriptor_path_pins);--descriptor_path_pins; }
static bool descriptor_path_same(void *context,const struct storage_node *a,const struct storage_node *b)
{ (void)context;return a->first_cluster==b->first_cluster; }
static void test_ofd_owned_mount_path(void)
{
    static const struct vfs_backend_ops ops={.lookup=descriptor_path_lookup,
        .retain=descriptor_path_retain,.release=descriptor_path_release,.same_node=descriptor_path_same,
        .file_open=descriptor_path_open,.file_read=descriptor_path_open_read,.file_close=descriptor_path_close};
    struct storage_node node={.type=RELIEFOS_FS_TYPE_DIR,.first_cluster=7};
    struct vfs_mount *mount=NULL;struct vfs_namespace ns={0};struct vfs_path root={0};
    assert(!vfs_mount_new(&ops,NULL,NULL,&node,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    assert(!vfs_namespace_root(&ns,&root));
    struct task *task=descriptor_audio_task(1100);descriptor_dispatch_task=task;
    struct trap_frame scope_frame={.rax=LINUX_SYS_OPENAT,.rdi=3};
    task_lookup_scope_begin(task,&scope_frame);
    struct task_lookup_path *operand=NULL;assert(!task_lookup_scope_next(task,&operand) && operand);
    operand->name=kernel_malloc(2);assert(operand->name);memcpy(operand->name,".",2);
    vfs_path_get(&root,&operand->root);vfs_path_get(&root,&operand->start);
    task_release_syscall_file(task);
    assert(!task->lookup_scope.armed && !task->lookup_scope.paths[0].name);
    int fd=alloc_task_fd(task,&node,RELIEFOS_O_RDONLY,"/old-name");assert(fd>=0);
    struct task_file *file=task_file_for_fd(task,fd);
    task_file_bind_path(file,&root);vfs_path_put(&root);
    assert(!vfs_file_open(&file->path_ref,LINUX_O_RDONLY,&file->provider_file) && file->provider_file);
    assert(vfs_namespace_destroy(&ns)==-RELIEFOS_EBUSY);
    fail_allocation=1;
    assert(task_duplicate_file_fd(task,fd,0,0)==-RELIEFOS_ENOMEM);
    fail_allocation=0;
    int alias=task_duplicate_file_fd(task,fd,0,0);assert(alias>=0 && alias!=fd);
    assert(descriptor_open_states==1 && !descriptor_open_closes);
    assert(task_file_for_fd(task,alias)->provider_file==task_file_for_fd(task,fd)->provider_file);
    struct task_file *held=task_file_get(task_file_for_fd(task,alias));assert(held);
    assert(vfs_path_node(&held->path_ref)->first_cluster==7);
    task_discard_file_fd(task,fd);task_discard_file_fd(task,alias);
    clear_task_files(task);free(task);
    assert(vfs_namespace_destroy(&ns)==-RELIEFOS_EBUSY);
    task_file_put(held);
    assert(!descriptor_open_states && descriptor_open_closes==1);
    assert(!vfs_namespace_destroy(&ns) && !descriptor_path_pins);
    descriptor_dispatch_task=NULL;
    puts("PASS OFD mount path survives dup, failed promotion, close and last in-flight reference");
}

/* Real canonical OFDs and VFS lifetimes; this provider is only the disk I/O
 * boundary. A retry must not reopen diagnostic names or re-read consumed data. */
static struct {unsigned char bytes[256];size_t size;} transfer_files[4];
static unsigned transfer_provider_pins,transfer_reads,transfer_writes,transfer_drains;
static struct kernel_wait_queue transfer_waiters={.lock=KERNEL_SPINLOCK_INIT};
static bool transfer_wait_write,transfer_wait_read,transfer_wait_sync;
static unsigned vector_wait_read_at,vector_wait_write_at;
static int vector_wait_status=-EAGAIN;
static unsigned vector_wait_partial;
/* Translate only the fake disk's sparse window; all VFS/OFD code is real. */
static uint64_t transfer_origin;
static unsigned transfer_index(const struct storage_node *node)
{assert(node && node->first_cluster>=500 && node->first_cluster<504);return node->first_cluster-500;}
static int transfer_lookup(void *context,const struct storage_node *parent,const char *name,struct storage_node *out)
{(void)context;(void)parent;(void)name;(void)out;return -ENOENT;}
static int transfer_retain(void *context,const struct storage_node *node,void **pin)
{assert(context==transfer_files && node && pin);++transfer_provider_pins;*pin=NULL;return 0;}
static void transfer_release(void *context,const struct storage_node *node,void *pin)
{assert(context==transfer_files && node && !pin && transfer_provider_pins && !transfer_waiters.count);--transfer_provider_pins;}
static bool transfer_same(void *context,const struct storage_node *a,const struct storage_node *b)
{assert(context==transfer_files);return a->first_cluster==b->first_cluster;}
static int transfer_stat(void *context,const struct vfs_path *path,struct linux_stat_abi *out)
{assert(context==transfer_files);*out=(struct linux_stat_abi){.st_size=(int64_t)(transfer_origin+transfer_files[transfer_index(vfs_path_node(path))].size)};return 0;}
static int transfer_read(void *context,const struct storage_node *node,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read,uint64_t mount_flags)
{
    (void)mount_flags;
    assert(context==transfer_files && transfer_provider_pins);unsigned index=transfer_index(node);++transfer_reads;*read=0;
    assert(offset>=transfer_origin);offset-=transfer_origin;
    if(vector_wait_read_at==transfer_reads) {
        vector_wait_read_at=0;
        if(vector_wait_partial){assert(offset<transfer_files[index].size && capacity);memcpy(buffer,transfer_files[index].bytes+offset,1);*read=1;}
        assert(!kernel_wait_queue_add(&transfer_waiters,descriptor_dispatch_task));return vector_wait_status;
    }
    if(transfer_wait_read){transfer_wait_read=false;assert(!kernel_wait_queue_add(&transfer_waiters,descriptor_dispatch_task));return -EAGAIN;}
    if(offset>=transfer_files[index].size)return 0;
    if(capacity>transfer_files[index].size-offset)capacity=(uint32_t)(transfer_files[index].size-offset);
    memcpy(buffer,transfer_files[index].bytes+offset,capacity);*read=capacity;return 0;
}
static int transfer_write(void *context,struct storage_node *node,uint64_t offset,const void *buffer,uint32_t length,uint32_t *written)
{
    assert(context==transfer_files && transfer_provider_pins);unsigned index=transfer_index(node);++transfer_writes;*written=0;
    assert(offset>=transfer_origin);offset-=transfer_origin;
    if(vector_wait_write_at==transfer_writes) {
        vector_wait_write_at=0;
        if(vector_wait_partial){assert(length && offset<sizeof(transfer_files[index].bytes));transfer_files[index].bytes[offset]=*(const unsigned char *)buffer;
            *written=1;if(offset+1>transfer_files[index].size)transfer_files[index].size=offset+1;node->size=transfer_origin+transfer_files[index].size;}
        assert(!kernel_wait_queue_add(&transfer_waiters,descriptor_dispatch_task));return vector_wait_status;
    }
    if(transfer_wait_write){transfer_wait_write=false;return -EAGAIN;}
    if(offset>sizeof(transfer_files[index].bytes) || length>sizeof(transfer_files[index].bytes)-offset)return -ENOSPC;
    memcpy(transfer_files[index].bytes+offset,buffer,length);*written=length;
    if(offset+length>transfer_files[index].size)transfer_files[index].size=offset+length;
    node->size=transfer_origin+transfer_files[index].size;return 0;
}
static int transfer_sync(void *context,const struct storage_node *node,bool filesystem,bool data_only)
{
    assert(context==transfer_files && node && !filesystem && data_only);
    if(transfer_wait_sync){transfer_wait_sync=false;return -EAGAIN;}return 0;
}
static const struct vfs_backend_ops transfer_ops={.lookup=transfer_lookup,.retain=transfer_retain,
    .release=transfer_release,.same_node=transfer_same,.getattr=transfer_stat,.read=transfer_read,.write=transfer_write,.sync=transfer_sync};
static int transfer_open(struct task *task,struct vfs_mount *mount,unsigned index)
{
    struct storage_node node={.type=RELIEFOS_FS_TYPE_FILE,.first_cluster=500+index,.size=transfer_origin+transfer_files[index].size};
    struct vfs_path path={0};assert(!vfs_path_anonymous(mount,&node,&path));
    int fd=alloc_task_fd(task,&node,RELIEFOS_O_RDWR,"/replaced/diagnostic-name");assert(fd>=0);
    task_file_bind_path(task_file_for_fd(task,fd),&path);vfs_path_put(&path);return fd;
}
int storage_read_node(const struct storage_node *node,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read)
{(void)node;(void)offset;(void)buffer;(void)capacity;(void)read;fputs("unexpected bare transfer read\n",stderr);abort();}
int storage_write_held_node(struct storage_node *node,uint64_t offset,const void *buffer,uint32_t length,uint32_t *written)
{(void)node;(void)offset;(void)buffer;(void)length;(void)written;abort();}
void storage_drain_task_io(uint32_t pid){assert(descriptor_dispatch_task && pid==descriptor_dispatch_task->pid);++transfer_drains;descriptor_dirent_io_pending=false;descriptor_stage_drained=true;}
uint64_t time_uptime_us(void){return 0;}
uint64_t time_work_counter_us(void) { return time_uptime_us(); }
/* Transfer completion is in this current task; the signal fixture exercises
 * the real destination-MM copy while an unrelated CR3 remains active. */
int user_copy_to_task(struct task *task,uint64_t address,const void *bytes,uint64_t length)
{
    assert(task==descriptor_dispatch_task);
    if(!user_range_writable(address,length))return -EFAULT;
    memcpy((void *)(uintptr_t)address,bytes,(size_t)length);return 0;
}

static void test_transfer_held_providers(void)
{
    struct task *task=descriptor_audio_task(1900);descriptor_dispatch_task=task;
    memset(transfer_files,0,sizeof(transfer_files));memcpy(transfer_files[0].bytes,"original payload",16);transfer_files[0].size=16;
    memcpy(transfer_files[2].bytes,"replacement data",16);transfer_files[2].size=16;
    struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR};struct vfs_mount *mount=NULL;struct vfs_namespace ns={0};
    assert(!vfs_mount_new(&transfer_ops,transfer_files,NULL,&root,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);mount=ns.root;
    int source=transfer_open(task,mount,0),target=transfer_open(task,mount,1);
    int64_t from=1,to=2;transfer_wait_write=true;transfer_reads=transfer_writes=0;
    assert(syscall_copy_file_range(source,(uintptr_t)&from,target,(uintptr_t)&to,5,0)==-EAGAIN);
    assert(transfer_reads==1 && from==1 && to==2);
    task_discard_file_fd(task,source);task_discard_file_fd(task,target);
    assert(transfer_provider_pins==3); /* Only the pending transfer owns old files. */
    int replacement_source=transfer_open(task,mount,2),replacement_target=transfer_open(task,mount,3);
    assert(replacement_source==source && replacement_target==target && transfer_provider_pins==5);
    memcpy(transfer_files[0].bytes+1,"XXXXX",5);from=77;to=88;
    assert(syscall_copy_file_range(source,(uintptr_t)&from,target,(uintptr_t)&to,5,0)==5);
    assert(from==6 && to==7 && transfer_reads==1 && !memcmp(transfer_files[1].bytes+2,"rigin",5));
    assert(!transfer_files[3].size && transfer_provider_pins==3);
    /* Copied data/ranges belong to the actual same inode, not fd equality. */
    from=0;to=1;
    assert(syscall_copy_file_range(source,(uintptr_t)&from,source,(uintptr_t)&to,3,0)==-EINVAL);
    from=0;to=40;
    assert(syscall_copy_file_range(source,(uintptr_t)&from,source,(uintptr_t)&to,3,0)==3);
    assert(!memcmp(transfer_files[2].bytes+40,"rep",3));
    task_file_for_fd(task,target)->flags|=RELIEFOS_O_APPEND;
    from=0;to=0;
    assert(syscall_copy_file_range(source,(uintptr_t)&from,target,(uintptr_t)&to,1,0)==-EBADF);
    assert(syscall_sendfile(target,source,(uintptr_t)&from,1)==-EINVAL);
    task_file_for_fd(task,target)->flags&=~RELIEFOS_O_APPEND;
    /* Interrupting a completed copy waiting for DSYNC returns accepted bytes
     * and publishes original offset snapshots rather than reporting EINTR. */
    task_file_for_fd(task,target)->flags|=LINUX_O_DSYNC;transfer_wait_sync=true;from=to=0;
    assert(syscall_copy_file_range(source,(uintptr_t)&from,target,(uintptr_t)&to,3,0)==-EAGAIN);
    assert(!from && !to && task_transfer_interrupt(task)==3 && from==3 && to==3);
    task_release_syscall_file(task);task_file_for_fd(task,target)->flags&=~LINUX_O_DSYNC;
    /* Cancellation with closed descriptors releases both provider lifetimes. */
    transfer_wait_read=true;
    assert(syscall_sendfile(target,source,(uintptr_t)&from,3)==-EAGAIN);
    assert(task_transfer_interrupt(task)==0);
    task_discard_file_fd(task,source);task_discard_file_fd(task,target);
    assert(transfer_provider_pins==3);
    task_release_syscall_file(task);assert(transfer_provider_pins==1 && transfer_drains && !transfer_waiters.count && !task->waiting_queue);
    assert(!vfs_namespace_destroy(&ns) && !transfer_provider_pins);
    clear_task_files(task);free(task);descriptor_dispatch_task=NULL;
    puts("PASS transfer provider/OFD pins survive read/write waits, fd close/reuse and input changes; buffered bytes, offsets, overlap, append and cancellation");
}

/* Stream queue/scheduler are the boundary here; the real VFS/OFD ownership
 * and buffer phase must survive both parked statuses, including partial output. */
static void test_transfer_blocked_stream(void)
{
    for(unsigned mode=1;mode<=2;++mode) {
        struct task *task=descriptor_audio_task(1901);descriptor_dispatch_task=task;
        struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR},fifo={.type=RELIEFOS_FS_TYPE_FIFO};
        struct vfs_namespace ns={0};struct vfs_mount *mount=NULL;
        memset(transfer_files,0,sizeof(transfer_files));memcpy(transfer_files[0].bytes,"original",8);transfer_files[0].size=8;
        assert(!vfs_mount_new(&transfer_ops,transfer_files,NULL,&root,&mount));
        assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
        int source=transfer_open(task,ns.root,0);
        int output=alloc_task_fd(task,&fifo,RELIEFOS_O_WRONLY|TASK_FILE_FLAG_PIPE,NULL);assert(output>=0);
        task_file_for_fd(task,output)->aux=0xf001;
        transfer_pipe_mode=mode;transfer_pipe_calls=transfer_pipe_bytes=0;
        int64_t offset=0;
        assert(syscall_sendfile(output,source,(uintptr_t)&offset,3)==(mode==1 ? KERNEL_SYSCALL_BLOCKED : -EAGAIN));
        assert(!offset && transfer_pipe_waiters.count==1);
        task_discard_file_fd(task,source);task_discard_file_fd(task,output);
        assert(transfer_provider_pins==2);
        memcpy(transfer_files[0].bytes,"changed!",8);
        assert(syscall_sendfile(output,source,(uintptr_t)&offset,3)==3 && offset==3);
        assert(transfer_pipe_bytes==3 && !memcmp(transfer_pipe_data,"ori",3));
        assert(!transfer_pipe_waiters.count && !task->waiting_queue && transfer_provider_pins==1);
        assert(!vfs_namespace_destroy(&ns) && !transfer_provider_pins);
        clear_task_files(task);free(task);descriptor_dispatch_task=NULL;
    }
    transfer_pipe_mode=0;
    puts("PASS transfer retains buffered prefix/OFDs across parked stream and partial-output queue waits");
}

struct dirent_catalog {unsigned root,pins;};
static struct dirent_catalog dirent_base={100,0},dirent_mounted={200,0};
static bool dirent_wait_metadata,dirent_bad_name;
static int dirent_metadata_error;
static struct kernel_wait_queue dirent_waiters={.lock=KERNEL_SPINLOCK_INIT};
static struct storage_node dirent_node(unsigned id)
{
    uint32_t type=id==204 ? RELIEFOS_FS_TYPE_SYMLINK : id==205 || id==206 ? RELIEFOS_FS_TYPE_DEVICE :
        id==201 || id==202 ? RELIEFOS_FS_TYPE_FILE : RELIEFOS_FS_TYPE_DIR;
    return (struct storage_node){.type=type,.first_cluster=id};
}
static int dirent_lookup(void *context,const struct storage_node *parent,const char *name,struct storage_node *out)
{
    struct dirent_catalog *catalog=context;
    if(catalog==&dirent_base && parent->first_cluster==100 && !strcmp(name,"point")){*out=dirent_node(101);return 0;}
    static const char *names[]={"file","sock","kid","sym","blk","chr"};
    if(catalog==&dirent_mounted && parent->first_cluster==200)
        for(unsigned i=0;i<6;++i)if(!strcmp(name,names[i])){*out=dirent_node(201+i);return 0;}
    return -ENOENT;
}
static int dirent_retain(void *context,const struct storage_node *node,void **pin)
{struct dirent_catalog *catalog=context;assert(node);++catalog->pins;*pin=NULL;return 0;}
static void dirent_release(void *context,const struct storage_node *node,void *pin)
{struct dirent_catalog *catalog=context;assert(node && !pin && catalog->pins);if(!--catalog->pins)assert(!dirent_waiters.count && !descriptor_dirent_io_pending);}
static bool dirent_same(void *context,const struct storage_node *a,const struct storage_node *b)
{(void)context;return a->first_cluster==b->first_cluster;}
static int dirent_stat(void *context,const struct vfs_path *path,struct linux_stat_abi *out)
{
    (void)context;unsigned id=vfs_path_node(path)->first_cluster;
    if(descriptor_dispatch_task)kernel_wait_queue_remove(&dirent_waiters,descriptor_dispatch_task);
    descriptor_dirent_io_pending=false;
    if(id==201 && dirent_metadata_error)return dirent_metadata_error;
    if(id==201 && dirent_wait_metadata) {
        dirent_wait_metadata=false;descriptor_dirent_io_pending=true;
        assert(!kernel_wait_queue_add(&dirent_waiters,descriptor_dispatch_task));return -EAGAIN;
    }
    uint32_t mode=id==201 ? 0100600 : id==202 ? 0140600 : id==204 ? 0120777 :
        id==205 ? 0060600 : id==206 ? 0020600 : 0040755;
    *out=(struct linux_stat_abi){.st_ino=id,.st_mode=mode,.st_size=id==201 ? 16 : 0};return 0;
}
static int dirent_read_directory(void *context,const struct storage_node *node,uint64_t *cursor,struct reliefos_dir_entry *entry,uint64_t mount_flags)
{
    (void)mount_flags;
    assert(context==&dirent_mounted && node->first_cluster==200);
    static const char *names[]={".","..","file","sock","kid","sym","blk","chr"};
    if(*cursor>=8)return 0;
    *entry=(struct reliefos_dir_entry){.type=*cursor==0 || *cursor==1 || *cursor==4 ? RELIEFOS_FS_TYPE_DIR :
        *cursor>=6 ? RELIEFOS_FS_TYPE_DEVICE : *cursor==5 ? RELIEFOS_FS_TYPE_SYMLINK : RELIEFOS_FS_TYPE_FILE};
    if(dirent_bad_name)memset(entry->name,'x',sizeof(entry->name));
    else strcpy(entry->name,names[*cursor]);
    ++*cursor;return 1;
}
int storage_readdir_node(const struct storage_node *node,uint64_t *cursor,struct reliefos_dir_entry *entry)
{(void)node;(void)cursor;(void)entry;abort();}
int proc_readdir(const char *name,uint64_t *cursor,struct reliefos_dir_entry *entry)
{(void)name;(void)cursor;(void)entry;abort();}
static void verify_dirent_records(const uint8_t *bytes,uint64_t length,bool wide)
{
    static const char *names[]={".","..","file","sock","kid","sym","blk","chr"};
    static const uint64_t inodes[]={200,200,201,202,203,204,205,206};
    static const uint8_t types[]={4,4,8,12,4,10,6,2};
    uint64_t at=0;
    for(unsigned i=0;i<8;++i) {
        if(i==2 && dirent_metadata_error==-ENOENT)continue;
        assert(length-at>=24);uint64_t inode=0,offset=0;uint16_t record=0;
        memcpy(&inode,bytes+at,8);memcpy(&offset,bytes+at+8,8);memcpy(&record,bytes+at+16,2);
        assert(record>=24 && !(record&7) && record<=length-at);
        assert(inode==inodes[i] && offset==i+1 && !strcmp((const char *)bytes+at+(wide ? 19 : 18),names[i]));
        assert(bytes[at+(wide ? 18 : record-1)]==types[i]);at+=record;
    }
    assert(at==length);
}
static void test_getdents_held_provider(void)
{
    static const struct vfs_backend_ops ops={.lookup=dirent_lookup,.retain=dirent_retain,
        .release=dirent_release,.same_node=dirent_same,.getattr=dirent_stat,.readdir=dirent_read_directory};
    struct vfs_namespace ns={0};struct vfs_mount *mount=NULL;struct storage_node root_node=dirent_node(100);
    assert(!vfs_mount_new(&ops,&dirent_base,NULL,&root_node,&mount));
    assert(!vfs_namespace_init(&ns,mount));vfs_mount_put(mount);
    struct vfs_path root={0},point={0},held={0};assert(!vfs_namespace_root(&ns,&root));
    assert(!vfs_path_lookup(&ns,&root,&root,"point",0,&point));root_node=dirent_node(200);
    assert(!vfs_mount_new(&ops,&dirent_mounted,NULL,&root_node,&mount));
    assert(!vfs_mount_attach(&ns,mount,&point));vfs_mount_put(mount);
    assert(!vfs_path_lookup(&ns,&root,&root,"point",0,&held));
    struct task *task=descriptor_audio_task(1902);descriptor_dispatch_task=task;
    const uint64_t calls[]={LINUX_SYS_GETDENTS,LINUX_SYS_GETDENTS64};
    for(unsigned wide=0;wide<2;++wide) {
        int fd=alloc_task_fd(task,vfs_path_node(&held),LINUX_O_RDONLY,"/obsolete/cover");assert(fd>=0);
        task_file_bind_path(task_file_for_fd(task,fd),&held);
        uint8_t storage[2049],*bytes=storage+1;const uint32_t capacity=2048; /* Linux permits unaligned output. */
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        int64_t length=syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity);
        assert(length>0);verify_dirent_records(bytes,(uint64_t)length,wide);task_release_syscall_file(task);
        /* A proc task may disappear after enumeration but before metadata.
         * Continue with later entries and their real cookies; a persistent
         * stale task must not hide every higher PID from ps/readdir. */
        struct task_file *raced=task_file_for_fd(task,fd);raced->offset=0;
        dirent_metadata_error=-ENOENT;
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        length=syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity);
        assert(length>0 && raced->offset==8);
        verify_dirent_records(bytes,(uint64_t)length,wide);task_release_syscall_file(task);
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity)==0);
        task_release_syscall_file(task);
        /* Hard metadata failures still surface without consuming the entry. */
        raced->offset=2;dirent_metadata_error=-EIO;
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity)==-EIO && raced->offset==2);
        task_release_syscall_file(task);dirent_metadata_error=0;
        assert(!task_begin_syscall_io(task,LINUX_SYS_LSEEK,fd,0));
        assert(syscall_seek_object(task,fd,3,RELIEFOS_SEEK_SET)==3);
        task_release_syscall_file(task);
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,24)==24);
        assert(!strcmp((const char *)bytes+(wide ? 19 : 18),"sock"));
        task_release_syscall_file(task);
        assert(!task_begin_syscall_io(task,LINUX_SYS_LSEEK,fd,0));
        assert(syscall_seek_object(task,fd,0,RELIEFOS_SEEK_CUR)==4);
        assert(syscall_seek_object(task,fd,-5,RELIEFOS_SEEK_CUR)==-EINVAL);
        task_release_syscall_file(task);
        struct task_file *file=task_file_for_fd(task,fd);file->offset=0;file->flags|=TASK_FILE_FLAG_PATH;
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity)==-EBADF);
        task_release_syscall_file(task);file->flags&=~TASK_FILE_FLAG_PATH;
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,1)==-EINVAL && !file->offset);
        task_release_syscall_file(task);dirent_bad_name=true;
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity)==-EIO && !file->offset);
        task_release_syscall_file(task);dirent_bad_name=false;
        /* A metadata wait after dot records preserves their buffer prefix and
         * the original OFD through numeric close/reuse. */
        dirent_wait_metadata=true;assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity)==-EAGAIN);
        assert(task->regular_io.active && task->regular_io.done && file->offset==2);
        task_discard_file_fd(task,fd);struct task_file *replacement=NULL;
        assert(task_allocate_fd(task,fd,&replacement)==fd);replacement->flags=TASK_FILE_FLAG_DEV_NULL;
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        length=syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity);
        assert(length>0);verify_dirent_records(bytes,(uint64_t)length,wide);task_release_syscall_file(task);
        assert(!replacement->offset);task_discard_file_fd(task,fd);
        fd=alloc_task_fd(task,vfs_path_node(&held),LINUX_O_RDONLY,"/obsolete/cover");assert(fd>=0);
        task_file_bind_path(task_file_for_fd(task,fd),&held);dirent_wait_metadata=true;
        assert(!task_begin_syscall_io(task,calls[wide],fd,0));
        assert(syscall_getdents_object(task,calls[wide],fd,(uintptr_t)bytes,capacity)==-EAGAIN);
        assert(dirent_waiters.count==1 && descriptor_dirent_io_pending);
        task_discard_file_fd(task,fd);task_release_syscall_file(task);
        assert(!dirent_waiters.count && !task->waiting_queue && !descriptor_dirent_io_pending);
    }
    struct vfs_path regular={0};assert(!vfs_path_lookup(&ns,&root,&root,"point/file",0,&regular));
    int fd=alloc_task_fd(task,vfs_path_node(&regular),LINUX_O_RDONLY,"/obsolete/file");assert(fd>=0);
    task_file_bind_path(task_file_for_fd(task,fd),&regular);vfs_path_put(&regular);
    assert(!task_begin_syscall_io(task,LINUX_SYS_LSEEK,fd,0));dirent_wait_metadata=true;
    struct task_file *original=task->syscall_file;
    assert(syscall_seek_object(task,fd,-1,RELIEFOS_SEEK_END)==-EAGAIN && original->io_owner==task->pid);
    struct task *other=descriptor_audio_task(1903);
    other->syscall_file=task_file_get(original);other->syscall_fd=fd;other->syscall_file_number=LINUX_SYS_LSEEK;
    assert(syscall_seek_object(other,fd,9,RELIEFOS_SEEK_SET)==-EAGAIN && !original->offset);
    task_release_syscall_file(other);clear_task_files(other);free(other);
    task_discard_file_fd(task,fd);struct task_file *replacement=NULL;
    assert(task_allocate_fd(task,fd,&replacement)==fd);replacement->flags=TASK_FILE_FLAG_DEV_NULL;
    assert(!task_begin_syscall_io(task,LINUX_SYS_LSEEK,fd,0));
    assert(syscall_seek_object(task,fd,-1,RELIEFOS_SEEK_END)==15 && original->offset==15 && !replacement->offset);
    assert(syscall_seek_object(task,fd,INT64_MAX,RELIEFOS_SEEK_CUR)==-EINVAL && original->offset==15);
    assert(syscall_seek_object(task,fd,8,3)==8 && syscall_seek_object(task,fd,8,4)==16);
    assert(syscall_seek_object(task,fd,16,3)==-ENXIO && syscall_seek_object(task,fd,16,4)==-ENXIO);
    task_release_syscall_file(task);task_discard_file_fd(task,fd);
    clear_task_files(task);free(task);descriptor_dispatch_task=NULL;
    assert(!vfs_mount_unmount(&ns,&held));vfs_path_put(&held);vfs_path_put(&point);vfs_path_put(&root);
    assert(!vfs_namespace_destroy(&ns) && !dirent_base.pins && !dirent_mounted.pins);
    puts("PASS getdents actual inode/type, mount-root dot-parent, old/new unaligned ABI, opaque seek cookies, retained metadata/positions across fd reuse and cancellation");
}

static void test_vector_held_provider(void)
{
    const struct {uint64_t number;bool writing,positional,current;} cases[]={
        {LINUX_SYS_READV,false,false,false},{LINUX_SYS_WRITEV,true,false,false},
        {LINUX_SYS_PREADV,false,true,false},{LINUX_SYS_PWRITEV,true,true,false},
        {LINUX_SYS_PREADV2,false,true,false},{LINUX_SYS_PWRITEV2,true,true,false},
        {LINUX_SYS_PREADV2,false,true,true},{LINUX_SYS_PWRITEV2,true,true,true}};
    for(unsigned wait=0;wait<2;++wait)for(unsigned which=0;which<sizeof(cases)/sizeof(cases[0]);++which) {
        struct task *task=descriptor_audio_task(1950+which);descriptor_dispatch_task=task;
        memset(transfer_files,0,sizeof(transfer_files));memcpy(transfer_files[0].bytes,"abcdef",6);transfer_files[0].size=6;
        transfer_reads=transfer_writes=0;vector_wait_status=wait ? KERNEL_SYSCALL_BLOCKED : -EAGAIN;vector_wait_partial=wait;
        struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR};struct vfs_mount *mount=NULL;
        assert(!vfs_mount_new(&transfer_ops,transfer_files,NULL,&root,&mount));
        int fd=transfer_open(task,mount,cases[which].writing ? 1 : 0);
        assert(!task_begin_syscall_io(task,cases[which].number,fd,0));
        struct task_file *original=task->syscall_file;
        original->offset=cases[which].positional && !cases[which].current ? 9 : 0;
        char left[4]="abc",right[4]="def";
        if(!cases[which].writing){memset(left,0,sizeof(left));memset(right,0,sizeof(right));}
        struct iovec vectors[2]={{left,3},{right,3}};
        uint64_t low=cases[which].current ? UINT64_MAX : 0,high=UINT64_C(0x9876543210abcdef);
        if(cases[which].writing)vector_wait_write_at=2;else vector_wait_read_at=2;
        assert(syscall_vector_io(task,cases[which].number,fd,(uintptr_t)vectors,2,low,high,0)==vector_wait_status);
        assert(task_vector_progress(task)==3+wait);
        assert(transfer_waiters.count==1 && original->io_owner==task->pid);
        task_discard_file_fd(task,fd);int replacement=transfer_open(task,mount,3);assert(replacement==fd);
        vectors[0]=(struct iovec){(void *)(uintptr_t)1,SIZE_MAX};vectors[1]=vectors[0];
        if(cases[which].writing){memcpy(left,"xxx",3);if(wait)right[0]='Z';}
        else memset(transfer_files[0].bytes,'X',3+wait); /* Accepted prefix must not replay. */
        kernel_wait_queue_remove(&transfer_waiters,task);
        struct trap_frame retry={.rax=cases[which].number,.rdi=(uint32_t)fd,.rsi=(uintptr_t)vectors,.rdx=2,
            .r10=low,.r8=high^UINT64_MAX};
        task_vector_enter(task,&retry); /* x86_64 consumes no pos_h bits. */
        assert(task->vector_io && task->syscall_file==original);
        assert(!task_begin_syscall_io(task,cases[which].number,fd,0));
        assert(syscall_vector_io(task,cases[which].number,fd,(uintptr_t)vectors,2,low,high,0)==6);
        if(cases[which].writing)assert(transfer_files[1].size==6 && !memcmp(transfer_files[1].bytes,"abcdef",6));
        else assert(!memcmp(left,"abc",3) && !memcmp(right,"def",3));
        assert(original->offset==(cases[which].positional && !cases[which].current ? 9 : 6));
        assert(!task_file_for_fd(task,fd)->offset && !transfer_files[3].size);
        task_release_syscall_file(task);task_discard_file_fd(task,fd);clear_task_files(task);free(task);
        descriptor_dispatch_task=NULL;vfs_mount_put(mount);assert(!transfer_provider_pins);
    }
    vector_wait_status=-EAGAIN;vector_wait_partial=0;
    for(unsigned allocation_failure=0;allocation_failure<2;++allocation_failure) {
        struct task *task=descriptor_audio_task(1970+allocation_failure);descriptor_dispatch_task=task;
        memset(transfer_files,0,sizeof(transfer_files));memcpy(transfer_files[0].bytes,"abcdef",6);transfer_files[0].size=6;
        transfer_reads=transfer_writes=0;struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR};struct vfs_mount *mount=NULL;
        assert(!vfs_mount_new(&transfer_ops,transfer_files,NULL,&root,&mount));int fd=transfer_open(task,mount,0);
        assert(!task_begin_syscall_io(task,LINUX_SYS_READV,fd,0));char left[3],right[3];struct iovec vectors[]={{left,3},{right,3}};
        if(allocation_failure) {
            fail_allocation=1;
            assert(syscall_vector_io(task,LINUX_SYS_READV,fd,(uintptr_t)vectors,2,0,0,0)==-ENOMEM);
            fail_allocation=0;assert(!task->vector_io && !transfer_reads && !transfer_waiters.count);
        } else {
            vector_wait_read_at=2;
            assert(syscall_vector_io(task,LINUX_SYS_READV,fd,(uintptr_t)vectors,2,0,0,0)==-EAGAIN);
            task_discard_file_fd(task,fd);assert(transfer_open(task,mount,3)==fd);
            struct trap_frame changed={.rax=LINUX_SYS_READV,.rdi=(uint32_t)fd,.rsi=(uintptr_t)(vectors+1),.rdx=1};
            task_vector_enter(task,&changed);
            assert(!task->vector_io && !task->syscall_file && !task->waiting_queue && !transfer_waiters.count);
            assert(transfer_provider_pins==2); /* Mount and replacement only. */
        }
        task_release_syscall_file(task);clear_task_files(task);free(task);descriptor_dispatch_task=NULL;
        vfs_mount_put(mount);assert(!transfer_provider_pins);
    }
    puts("PASS ordinary vectors retain accepted prefixes/OFD/imported iovecs through EAGAIN/parked partial I/O, fd reuse, positional variants, cancellation and OOM");
}

static void test_vector_native_position(void)
{
    const struct {uint64_t number;bool writing;} cases[]={
        {LINUX_SYS_PREADV,false},{LINUX_SYS_PWRITEV,true},
        {LINUX_SYS_PREADV2,false},{LINUX_SYS_PWRITEV2,true}};
    for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        struct task *task=descriptor_audio_task(1980+i);descriptor_dispatch_task=task;
        transfer_origin=UINT64_C(0x100000007);
        memset(transfer_files,0,sizeof(transfer_files));memcpy(transfer_files[0].bytes,"abcdef",6);transfer_files[0].size=6;
        struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR};struct vfs_mount *mount=NULL;
        assert(!vfs_mount_new(&transfer_ops,transfer_files,NULL,&root,&mount));
        int fd=transfer_open(task,mount,cases[i].writing ? 1 : 0);
        assert(!task_begin_syscall_io(task,cases[i].number,fd,0));
        task->syscall_file->offset=21;char bytes[6]="abcdef";
        if(!cases[i].writing)memset(bytes,0,sizeof(bytes));
        struct iovec vectors[]={{bytes,2},{bytes+2,4}};
        assert(syscall_vector_io(task,cases[i].number,fd,(uintptr_t)vectors,2,
            UINT64_C(0x100000007),UINT64_C(0xfedcba9876543210),UINT64_C(0x100000000))==6);
        assert(task->syscall_file->offset==21 && !memcmp(bytes,"abcdef",6));
        if(cases[i].writing)assert(transfer_files[1].size==6 && !memcmp(transfer_files[1].bytes,"abcdef",6));
        task_release_syscall_file(task);clear_task_files(task);free(task);descriptor_dispatch_task=NULL;
        vfs_mount_put(mount);assert(!transfer_provider_pins);transfer_origin=0;
    }
    /* Same low32 position but a changed high32 is a new operation, even when
     * the number, FD and iov pointer match a parked request. */
    struct task *task=descriptor_audio_task(1985);descriptor_dispatch_task=task;
    memset(transfer_files,0,sizeof(transfer_files));memcpy(transfer_files[0].bytes,"abcdef",6);transfer_files[0].size=6;
    struct storage_node root={.type=RELIEFOS_FS_TYPE_DIR};struct vfs_mount *mount=NULL;
    assert(!vfs_mount_new(&transfer_ops,transfer_files,NULL,&root,&mount));int fd=transfer_open(task,mount,0);
    assert(!task_begin_syscall_io(task,LINUX_SYS_PREADV,fd,0));char bytes[6];struct iovec vectors[]={{bytes,3},{bytes+3,3}};
    transfer_reads=0;vector_wait_read_at=2;
    assert(syscall_vector_io(task,LINUX_SYS_PREADV,fd,(uintptr_t)vectors,2,0,0,0)==-EAGAIN);
    struct trap_frame changed={.rax=LINUX_SYS_PREADV,.rdi=(uint32_t)fd,.rsi=(uintptr_t)vectors,.rdx=2,.r10=UINT64_C(0x100000000)};
    task_vector_enter(task,&changed);
    assert(!task->vector_io && !task->syscall_file && !task->waiting_queue && !transfer_waiters.count);
    clear_task_files(task);free(task);descriptor_dispatch_task=NULL;vfs_mount_put(mount);assert(!transfer_provider_pins);
    puts("PASS native x86_64 vector full64 position, ignored pos_h/flags high bits and changed-position cancellation");
}

static void test_block_description_lifetime(void)
{
    struct task *task=calloc(1,sizeof(*task));assert(task);
    sched_task_limits(task)->nofile.rlim_cur=64;
    struct storage_node node={.type=RELIEFOS_FS_TYPE_DEVICE,.flags=STORAGE_NODE_FLAG_DEV_NODE|STORAGE_NODE_FLAG_DEV_BLOCK,
        .first_cluster=STORAGE_DEV_KIND_DISK,.volume_id=STORAGE_BLOCK_VOLUME_ID(0,-1)};
    int fd=alloc_task_fd(task,&node,TASK_FILE_FLAG_DEV_NODE|TASK_FILE_FLAG_DEV_BLOCK,"block-owner");assert(fd>=0);
    struct task_file *file=task_file_for_fd(task,fd);assert(!storage_disk_block_get(0,&file->block_ref));
    struct task_file alias={0};assert(!task_file_reference(&alias,file) && fixture_block_refs==1);
    assert(file->description && !file->block_ref.device && task_file_description(file)->block_ref.device);
    clear_task_file(file);assert(fixture_block_refs==1);
    clear_task_file(&alias);assert(!fixture_block_refs);
    sched_task_file_release(task);free(task);
    puts("PASS block OFD ownership moves on promotion, survives dup, releases once on final close");
}

/** @brief Common signal/replacement/exit cleanup drains before staged aliases.
 * The provider queues an incomplete read; the real descriptor cancellation
 * removes its wait, drains it, frees the stage, and releases the admitted OFD.
 */
static void test_regular_stage_common_cancel(void)
{
    struct task *task = descriptor_audio_task(1991); task->kind = TASK_KIND_USER;
    descriptor_dispatch_task = task;
    memset(transfer_files, 0, sizeof(transfer_files));
    memcpy(transfer_files[0].bytes, "abcdef", 6); transfer_files[0].size = 6;
    struct storage_node root = {.type=RELIEFOS_FS_TYPE_DIR}; struct vfs_mount *mount = NULL;
    assert(!vfs_mount_new(&transfer_ops, transfer_files, NULL, &root, &mount));
    int fd = transfer_open(task, mount, 0); assert(!task_begin_syscall_io(task, LINUX_SYS_READ, fd, 0));
    char bytes[6] = {0}; transfer_wait_read = true;
    assert(syscall_regular_io(task, task->syscall_file, (uintptr_t)bytes, sizeof(bytes), 0, false, false) == -EAGAIN);
    assert(regular_stage_find(task) && descriptor_stage_references && transfer_waiters.count == 1);
    descriptor_require_stage_drain = true; descriptor_stage_drained = false;
    task_release_syscall_file(task);
    assert(descriptor_stage_drained && !descriptor_stage_references && !regular_stage_find(task));
    assert(!task->syscall_file && !task->regular_io.active && !task->waiting_queue && !transfer_waiters.count);
    descriptor_require_stage_drain = false;
    task_discard_file_fd(task, fd); clear_task_files(task); free(task);
    descriptor_dispatch_task = NULL; vfs_mount_put(mount); assert(!transfer_provider_pins);
    puts("PASS common cancellation drains queued provider before releasing staged aliases and OFD");
}

/** @brief Count OFDs across aliases, retained I/O and final release. */
static void test_proc_ofd_lifetime(void)
{
    uint64_t before = proc_open_file_count();
    struct task *task = calloc(1, sizeof(*task));
    assert(task);
    task->limits.nofile.rlim_cur = 32;
    struct task_file *file;
    int fd = task_allocate_fd(task, 3, &file);
    assert(fd == 3);
    assert(proc_open_file_count() == before + 1);
    struct task_file *held = task_file_get(file);
    assert(held);
    int alias = task_duplicate_file_fd(task, fd, 4, 0);
    assert(alias == 4);
    assert(proc_open_file_count() == before + 1);
    task_discard_file_fd(task, fd);
    task_discard_file_fd(task, alias);
    assert(proc_open_file_count() == before + 1);
    task_file_put(held);
    assert(proc_open_file_count() == before);
    sched_task_file_release(task);
    free(task);
    puts("PASS proc file-nr counts OFDs across dup, close and retained I/O");
}

int main(void)
{
    kernel_objects_init();
    test_socket_descriptor_permissions();
    test_socket_record_locks();
    test_ofd_record_lock_lifetime();
    test_record_lock_retry_description();
    test_proc_ofd_lifetime();
    assert(!audio_character_init());
    assert(!drm_character_init());
    test_block_description_lifetime();
    test_regular_stage_common_cancel();
    test_vector_held_provider();
    test_vector_native_position();
    test_getdents_held_provider();
    test_transfer_blocked_stream();
    test_transfer_held_providers();
    test_ofd_owned_mount_path();
    test_busy_module_unload_dispatch();
    test_module_init_error_dispatch();
    test_finit_module_retry_description();
    test_fd_metadata_retry_description();
    test_mm_final_eagain_dispatch();
    test_swap_contention_frame_dispatch();
    test_mmap_retry_description();
    test_standard_character_stat();
    test_materialized_console_permissions();
    test_namespace_chown();
    test_finit_preflight_before_allocation();
    test_finit_preflight_retires_other_io();
    test_regular_inode_writer_ofd_lifetime();
    test_path_status_flags();
    test_nonblocking_drm_read_dispatch();
    test_audio_write_batch();
    test_unix_network_namespace();
    test_unix_network_namespace_path();
    test_unix_socket_registry_growth();
    test_unix_listener_backlog_boundaries();
    test_unix_listener_backlog_growth();
    struct audio_test_card stat_cards[2];
    audio_test_card_init(&stat_cards[0]);
    audio_test_card_init(&stat_cards[1]);
    struct storage_node sound_node = {.flags = STORAGE_NODE_FLAG_AUDIO_PCM,
        .volume_id = AUDIO_DEVICE_VOLUME_ID(stat_cards[1].id, 7, AUDIO_CAPTURE)};
    struct linux_stat_abi sound_stat={.st_mode=LINUX_S_IFCHR};
    devfs_stat_identity(&sound_stat,&sound_node);
    assert(sound_stat.st_rdev == ((116u << 8) | 63u));
    sound_node.flags = STORAGE_NODE_FLAG_AUDIO_CONTROL;
    sound_node.volume_id = stat_cards[1].id;
    devfs_stat_identity(&sound_stat,&sound_node);
    assert(sound_stat.st_rdev == ((116u << 8) | 32u));
    sound_node.flags = STORAGE_NODE_FLAG_AUDIO_MIXER;
    devfs_stat_identity(&sound_stat,&sound_node);
    assert(sound_stat.st_rdev == ((14u << 8) | 16u));
    sound_node.flags = STORAGE_NODE_FLAG_DEV_NODE;
    sound_node.first_cluster = STORAGE_DEV_KIND_AUDIO;
    devfs_stat_identity(&sound_stat,&sound_node);
    assert(sound_stat.st_rdev == ((14u << 8) | 3u));
    assert(!audio_unregister_card(stat_cards[0].id, 0));
    assert(!audio_unregister_card(stat_cards[1].id, 0));
    struct task_file pipe = {.flags = TASK_FILE_FLAG_PIPE};
    struct linux_stat_abi pipe_stat = {.st_mode = 0020660, .st_rdev = 1};
    linux_stat_fd_type(&pipe_stat, &pipe);
    assert(pipe_stat.st_mode == (LINUX_S_IFIFO | 0600) && pipe_stat.st_rdev == 0);
    pipe.flags |= TASK_FILE_FLAG_PIPE_WRITE;
    pipe_stat.st_mode = 0100644;
    linux_stat_fd_type(&pipe_stat, &pipe);
    assert(pipe_stat.st_mode == (LINUX_S_IFIFO | 0600));
    struct task_file device = {.flags = TASK_FILE_FLAG_DEV_NULL};
    struct linux_stat_abi device_stat = {.st_mode = 0020660, .st_rdev = 1};
    linux_stat_fd_type(&device_stat, &device);
    linux_stat_fd_type(&device_stat, NULL);
    assert(device_stat.st_mode == 0020660 && device_stat.st_rdev == 1);
    puts("PASS stat pipe endpoints report FIFO; character devices remain unchanged");
    test_flock_promotion();
    test_console_flock();
    test_device_flock_identity();
    test_epoll_open_file_description_lifetime();
    test_epoll_eventfd_dup_readiness();
    test_epoll_clone_description_lifetime();
    test_epoll_pty_description_lifetime();
    test_epoll_zero_mask_hup_and_oneshot_rearm();
    test_epoll_scm_rights_watch_lifetime();
    test_epoll_fd_poll_readiness();
    test_epoll_inflight_and_nested_cycle();
    test_pty_descriptions();
    test_pty_endpoint_path_full_id_range();
    test_pty_alias_capacity();
    test_console_descriptions();
    test_audio_control_descriptions();
    test_audio_pcm_descriptions();
    test_audio_oss_descriptions();
    for (unsigned mode = 0; mode < 4; ++mode) {
        test_audio_scm_rights(1, mode);
        test_audio_scm_rights(0, mode);
    }
    struct task *task = calloc(1, sizeof(*task));
    assert(task);
    sched_task_limits(task)->nofile.rlim_cur = 1024;
    struct task_file *slot;
    assert(task_allocate_fd(task, 0, &slot) == 3);
    slot->flags = TASK_FILE_FLAG_PIPE;
    struct vfs_namespace anonymous_ns={0};struct vfs_path anonymous_root={0};struct linux_stat_abi anonymous_stat;
    writer_namespace_open(&anonymous_ns,task,&anonymous_root);
    assert(!syscall_metadata(&anonymous_ns,task,LINUX_SYS_NEWFSTATAT,3,(uintptr_t)"",(uintptr_t)&anonymous_stat,LINUX_AT_EMPTY_PATH,0));
    assert((anonymous_stat.st_mode&LINUX_S_IFMT)==LINUX_S_IFIFO);
    assert(syscall_metadata(&anonymous_ns,task,LINUX_SYS_NEWFSTATAT,3,(uintptr_t)"entry",(uintptr_t)&anonymous_stat,LINUX_AT_EMPTY_PATH,0)==-RELIEFOS_ENOTDIR);
    assert(syscall_metadata(&anonymous_ns,task,LINUX_SYS_NEWFSTATAT,3,(uintptr_t)"",(uintptr_t)&anonymous_stat,0,0)==-RELIEFOS_ENOENT);
    assert(syscall_metadata(&anonymous_ns,task,LINUX_SYS_NEWFSTATAT,(uint64_t)-1,(uintptr_t)"",(uintptr_t)&anonymous_stat,LINUX_AT_EMPTY_PATH,0)==-RELIEFOS_EBADF);
    writer_namespace_close(&anonymous_ns,task,&anonymous_root);
    slot->flags = 0;
    puts("PASS AT_EMPTY_PATH anonymous descriptor resolution and invalid-path errors");
    slot->offset = 123;
    slot->kind = TASK_FILE_KIND_SIGNALFD;
    slot->aux = 1ULL << 35;
    assert(task_duplicate_file_fd(task, 3, 100, 1) == 100);
    assert(task_dup2_fd(task, 100, 700) == 700);
    assert(task_file_for_fd(task, 100) == task_file_for_fd(task, 700));
    assert(task_file_for_fd(task, 700)->offset == 123);
    assert(task_file_for_fd(task, 700)->kind == TASK_FILE_KIND_SIGNALFD);
    task_file_for_fd(task, 100)->aux = 1ULL << 34;
    assert(task_file_for_fd(task, 700)->aux == (1ULL << 34));
    assert(task_descriptor_for_fd(task, 100)->fd_flags == 1);
    assert(task_descriptor_for_fd(task, 700)->fd_flags == 0);
    assert(task_file_for_fd(task, 3)->references == 3);
    /* Reject failed expansion without consuming an OFD reference or fd. */
    fail_allocation = 1;
    assert(task_dup2_fd(task, 100, 900) == -RELIEFOS_ENOMEM);
    assert(task_file_for_fd(task, 900) == NULL);
    assert(task_file_for_fd(task, 3)->references == 3);
    fail_allocation = 0;
    assert(task_dup2_fd(task, 100, 900) == 900);
    assert(task_dup2_fd(task, 999, 900) == -RELIEFOS_EBADF);
    assert(task_file_for_fd(task, 3)->references == 4);
    struct task waiter = {.pid = 777, .state = TASK_BLOCKED};
    reliefos_flocks[0] = (struct reliefos_flock_entry){.used = 1,
        .type = RELIEFOS_FLOCK_EX, .owner = task_file_for_fd(task, 3)};
    kernel_wait_queue_init(&reliefos_flocks[0].waiters);
    assert(kernel_wait_queue_add(&reliefos_flocks[0].waiters, &waiter) == 0);
    sched_task_limits(task)->nofile.rlim_cur = 4;
    assert(task_allocate_fd(task, 0, &slot) == -RELIEFOS_EMFILE);
    assert(task_dup2_fd(task, 900, 900) == 900);
    task_discard_file_fd(task, 0);
    assert(task_allocate_fd(task, 0, &slot) == 0);
    task_discard_file_fd(task, 0);
    assert(task_allocate_fd(task, 0, &slot) == 0);
    task_discard_file_fd(task, 0);
    for (int fd = 3; fd < 1024; ++fd) {
        task_discard_file_fd(task, fd);
        if (fd < 900) assert(reliefos_flocks[0].used && waiter.waiting_queue);
    }
    assert(!reliefos_flocks[0].used && !waiter.waiting_queue && !reliefos_flocks[0].waiters.count);
    assert(task_allocate_fd(task, 0, &slot) == 0 && !slot->kind);
    task_discard_file_fd(task, 0);
    task->signalfd_vectors = kernel_malloc(9 * sizeof(struct iovec));
    assert(task->signalfd_vectors);
    task->signalfd_waiting = true;
    task->signalfd_wait_mask = UINT64_MAX;
    task->socket_io_deadline = 1234567;
    task->socket_io_timed = true;
    task_release_syscall_file(task);
    assert(!task->signalfd_vectors && !task->signalfd_waiting && !task->signalfd_wait_mask);
    assert(!task->socket_io_deadline && !task->socket_io_timed);
    puts("PASS syscall-file cleanup clears a completed socket timeout deadline");
    sched_task_file_release(task);
    free(task);
    drm_character_exit();
    audio_character_exit();
    puts("PASS actual fd table: growth, shared OFD, failure rollback, stdio reuse, limit lowering");
}

/* Real counted UNIX address parsing runs in this fixture. Only filesystem
 * endpoint resolution is outside its scope and must abort if ever reached;
 * actual inode/DAC/bind cases live in mount_backend_test and the native probe. */
int syscall_unix_path(struct vfs_namespace *ns,struct task *task,const char *name,
                          int mode,struct vfs_path *out)
{ (void)ns;(void)task;(void)name;(void)mode;(void)out;abort(); }
