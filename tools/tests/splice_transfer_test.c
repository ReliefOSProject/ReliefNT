/* SPDX-License-Identifier: Apache-2.0 */
/* Production pipe, transfer and wait code with controlled providers.
 * The native probe covers the real MM and syscall entry separately. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/console.h>
#include "../../kernel/syscall/ipc/ipc.c"
#include "../../kernel/syscall/io/transfer.c"
#include "splice_helpers.inc"

static struct task tasks[2];
static struct task *current;
static struct task_file files[8], provider;
static struct task_file *descriptors[8];
static int allocation_budget = -1;
static unsigned allocations, pins, unpins, drains, notifications, sync_calls;
static const unsigned char *pending_bytes;
static unsigned char pending_value, provider_token;
static unsigned char source[8192], sink[8192];
static _Alignas(4096) unsigned char user_pages[8192];
static unsigned provider_calls, accepted;
static int provider_mode, sync_waits, prepare_waits;
static unsigned socket_waits;
static bool daemon_eagain;
enum { IO_NORMAL, IO_WAIT, IO_SHORT, IO_SHORT_WAIT, IO_ERROR, IO_DAEMON, IO_ACCEPT_WAIT, IO_SECOND_WAIT };

void *kernel_malloc(size_t length)
{
    if (!allocation_budget) return NULL;
    if (allocation_budget > 0) --allocation_budget;
    void *memory = calloc(1, length);
    if (memory) ++allocations;
    return memory;
}
void kernel_free(void *memory)
{ if (memory) { assert(allocations); --allocations; free(memory); } }
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }
void kernel_spin_init(struct kernel_spinlock *lock) { lock->state = 0; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ (void)lock; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)lock; (void)flags; }
struct task *sched_current_task(void) { return current; }
uint32_t sched_current_pid(void) { return current->pid; }
void sched_block_current(void) { current->state = TASK_BLOCKED; }
void sched_sleep_current_until(uint64_t tick) { (void)tick; sched_block_current(); }
void sched_wake_interruptible(struct task *task)
{ if (task->state == TASK_BLOCKED) task->state = TASK_READY; }
bool sched_try_wake_interruptible(struct task *task)
{ bool blocked = task->state == TASK_BLOCKED; sched_wake_interruptible(task); return blocked; }
void sched_mark_ready(uint32_t pid)
{ for (unsigned i = 0; i < 2; ++i) if (tasks[i].pid == pid) sched_wake_interruptible(&tasks[i]); }
int sched_signal_user_task(uint32_t pid, int signal)
{ assert(pid == current->pid && signal == 13); return 0; }
int kernel_signal_queue_task(struct task *task, int signal)
{ assert(task == current && signal == LINUX_SIGXFSZ); return 0; }
uint64_t time_work_counter_us(void) { return 0; }
struct task_file *task_file_for_fd(struct task *task, int fd)
{ assert(task == current); return fd >= 0 && fd < 8 ? descriptors[fd] : NULL; }
struct task_file *task_file_get(struct task_file *file)
{ if (file) { assert(file->references); ++file->references; } return file; }
void task_file_put(struct task_file *file)
{
    if (!file) return;
    assert(file->references);
    if (!--file->references && (file->flags & TASK_FILE_FLAG_PIPE)) task_pipe_release(file);
}
int storage_inode_put(struct storage_inode_ref *inode) { assert(!inode); return 0; }
void storage_set_io_async_context(bool enabled) { assert(!enabled); }
void storage_release_task_io(uint32_t pid) { assert(pid == current->pid); }
void storage_drain_task_io(uint32_t pid)
{
    assert(pid == tasks[0].pid || pid == tasks[1].pid);
    /* ASan checks that a submitted mapping survives until its drain finishes. */
    if (pending_bytes) { assert(*pending_bytes == pending_value); pending_bytes = NULL; }
    ++drains;
}
bool fuse_daemon_replied_eagain(const struct task *task)
{ assert(task == current); return daemon_eagain; }
int swap_prepare_user_range(struct task *task, uint64_t address, uint64_t length, bool writing)
{
    assert(task == current); (void)address; (void)length; (void)writing;
    if (prepare_waits) { --prepare_waits; return SWAP_STORAGE_CONTENDED; }
    return 0;
}
bool user_range_ok(uint64_t address, uint64_t length)
{ return address >= 4096 && length < 0x80000000u; }
bool user_range_writable(uint64_t address, uint64_t length)
{ return user_range_ok(address, length); }
int user_copy_from_task(struct task *task, void *out, uint64_t address, uint64_t length)
{ assert(task == current); memcpy(out, (void *)(uintptr_t)address, length); return 0; }
int user_copy_to_task(struct task *task, uint64_t address, const void *bytes, uint64_t length)
{ assert(task == current); memcpy((void *)(uintptr_t)address, bytes, length); return 0; }
int user_pin_read_page_cow(struct task *task, uint64_t address, struct paging_writable_alias *pin)
{ assert(task == current && !pin->physical); pin->physical = address; ++pins; return 0; }
void user_unpin_read_page(struct paging_writable_alias *pin)
{ assert(pin->physical); pin->physical = 0; ++unpins; }
void *mm_phys_to_virt(uint64_t physical) { return (void *)(uintptr_t)physical; }
const struct storage_node *vfs_path_node(const struct vfs_path *path)
{ return path == &provider.path_ref ? &provider.node : NULL; }
void vfs_notify_event(const struct vfs_path *path, uint32_t mask)
{ assert(path && (mask == IN_ACCESS || mask == IN_MODIFY)); ++notifications; }

/** @brief Inject provider status independently of the bytes accepted on this call. */
static int provider_io(uint64_t offset, void *buffer, uint32_t length, uint32_t *count, bool writing)
{
    assert(offset + length <= sizeof(source));
    ++provider_calls; *count = 0;
    if (pending_bytes) { assert(pending_bytes == buffer); pending_bytes = NULL; }
    if (provider_calls == 1 && provider_mode == IO_ERROR) return -EIO;
    if (provider_calls == 1 && provider_mode == IO_DAEMON) { daemon_eagain = true; return -EAGAIN; }
    if ((provider_calls == 1 && provider_mode == IO_WAIT) ||
        (provider_calls == 2 && provider_mode == IO_SECOND_WAIT)) {
        pending_bytes = buffer; pending_value = *(unsigned char *)buffer; return -EAGAIN;
    }
    if (provider_calls == 1 && (provider_mode == IO_SHORT || provider_mode == IO_SHORT_WAIT) && length > 17) length = 17;
    if (writing) memcpy(sink + offset, buffer, length);
    else memcpy(buffer, source + offset, length);
    accepted += length; *count = length;
    if (provider_calls == 1 && (provider_mode == IO_SHORT_WAIT || provider_mode == IO_ACCEPT_WAIT)) {
        pending_bytes = buffer; pending_value = *(unsigned char *)buffer; return -EAGAIN;
    }
    return 0;
}
int vfs_file_read(struct vfs_open_file *file, uint64_t offset, void *buffer, uint32_t length, uint32_t *count)
{ assert(file == (void *)&provider_token); return provider_io(offset, buffer, length, count, false); }
int vfs_file_write(struct vfs_open_file *file, uint64_t offset, const void *buffer, uint32_t length, uint32_t *count)
{ assert(file == (void *)&provider_token); return provider_io(offset, (void *)buffer, length, count, true); }
int vfs_path_read_cursor(const struct vfs_path *path, uint64_t offset, void *buffer, uint32_t length,
                          uint32_t *count, struct storage_read_cursor *cursor)
{ assert(path == &provider.path_ref); (void)cursor; return provider_io(offset, buffer, length, count, false); }
int vfs_path_write(const struct vfs_path *path, uint64_t offset, const void *buffer, uint32_t length, uint32_t *count)
{ assert(path == &provider.path_ref); return provider_io(offset, (void *)buffer, length, count, true); }
int vfs_file_sync(struct vfs_open_file *file, bool data_only)
{ assert(file == (void *)&provider_token); (void)data_only; ++sync_calls; return sync_waits-- > 0 ? -EAGAIN : 0; }
int vfs_path_sync_after_write(const struct vfs_path *path, bool data_only)
{ assert(path == &provider.path_ref); return vfs_file_sync((void *)&provider_token, data_only); }
int task_socket_splice_read(struct task_file *file, void *buffer, uint32_t length, bool nonblocking)
{
    assert(file == &provider); (void)nonblocking;
    if (socket_waits) { --socket_waits; return KERNEL_SYSCALL_BLOCKED; }
    uint32_t read = 0;
    int rc = provider_io(0, buffer, length, &read, false);
    return read ? (int)read : rc;
}
int task_inet_read(struct task_file *file, void *buffer, uint32_t length)
{ (void)file; (void)buffer; (void)length; abort(); }
int task_socket_write(struct task_file *file, const void *buffer, uint32_t length)
{
    assert(file == &provider && length <= sizeof(sink));
    memcpy(sink, buffer, length);
    ++provider_calls; accepted += length;
    return (int)length;
}
int task_inet_write(struct task_file *file, const void *buffer, uint32_t length)
{ (void)file; (void)buffer; (void)length; abort(); }
bool task_socket_is_stream(const struct task_file *file)
{ assert(file == &provider); return false; }

/** @brief Create two retained endpoints without unrelated VFS identity setup. */
static void new_pipe(unsigned index)
{
    int error = 0; struct task_pipe *pipe = task_pipe_create(NULL, &error);
    assert(pipe && !error);
    for (unsigned i = 0; i < 2; ++i) {
        struct task_file *file = &files[index + i];
        *file = (struct task_file){.used = 1, .references = 1, .aux = pipe->handle,
            .flags = TASK_FILE_FLAG_PIPE | (i ? TASK_FILE_FLAG_PIPE_WRITE | RELIEFOS_O_WRONLY : RELIEFOS_O_RDONLY)};
        task_pipe_retain(file); descriptors[index + i] = file;
    }
}

/** @brief Start an isolated case with one externally owned reference per OFD. */
static void reset(void)
{
    assert(!allocations && !task_pipes && !pending_bytes);
    memset(tasks, 0, sizeof(tasks)); memset(files, 0, sizeof(files)); memset(descriptors, 0, sizeof(descriptors));
    tasks[0].pid = 31; tasks[1].pid = 32; current = &tasks[0];
    for (unsigned i = 0; i < 2; ++i) { tasks[i].kind = TASK_KIND_USER; tasks[i].limits.fsize.rlim_cur = UINT64_MAX; }
    provider = (struct task_file){.used = 1, .references = 1, .flags = RELIEFOS_O_RDWR,
        .node = {.type = RELIEFOS_FS_TYPE_FILE}, .provider_file = (void *)&provider_token};
    descriptors[4] = &provider;
    provider_calls = accepted = drains = notifications = sync_calls = pins = unpins = 0;
    allocation_budget = -1; provider_mode = IO_NORMAL; sync_waits = prepare_waits = 0; daemon_eagain = false;
    socket_waits = 0;
    for (unsigned i = 0; i < sizeof(source); ++i) source[i] = (unsigned char)(i * 17u + 3u);
    memcpy(user_pages, source, sizeof(source)); memset(sink, 0, sizeof(sink));
    new_pipe(0); new_pipe(2);
}

/** @brief Close original owners and require exact resource retirement. */
static void finish(void)
{
    allocation_budget = -1;
    for (unsigned i = 0; i < 2; ++i) task_transfer_cancel(&tasks[i]);
    for (unsigned i = 0; i < 4; ++i) if (files[i].references) task_file_put(&files[i]);
    assert(provider.references == 1);
    assert(!allocations && !task_pipes && !pipe_users && pins == unpins && !pending_bytes);
}

/** @brief Enter the actual splice handler with implicit offsets. */
static int64_t move(int input, int output, uint64_t length)
{ return syscall_splice(LINUX_SYS_SPLICE, input, 0, output, 0, length, LINUX_SPLICE_F_NONBLOCK); }

/** @brief Keep original provider, page and output slot across waits and FD reuse. */
static void read_wait_and_reuse(void)
{
    reset(); provider_mode = IO_WAIT; unsigned baseline = allocations;
    assert(move(4, 1, 4096) == -EAGAIN && current->transfer_io && pending_bytes);
    assert(task_pipe_for_file(&files[1])->write_owner == current->pid && allocations > baseline);
    descriptors[4] = NULL; current = &tasks[1];
    assert(task_pipe_write(&files[1], source, 1) == KERNEL_SYSCALL_BLOCKED && current->waiting_queue);
    current = &tasks[0];
    assert(move(4, 1, 4096) == 4096 && !current->transfer_io && provider.offset == 4096);
    assert(tasks[1].state == TASK_READY && !task_pipe_for_file(&files[1])->write_owner);
    unsigned char out[4096]; assert(task_pipe_read(&files[0], out, sizeof(out)) == 4096 && !memcmp(out, source, 4096));
    assert(notifications == 2); finish();
}

/** @brief Hold a source head until output completes and drain before releasing pages. */
static void write_wait_and_short(void)
{
    for (int mode = IO_WAIT; mode <= IO_SHORT_WAIT; ++mode) {
        reset(); provider_mode = mode; struct iovec vector = {user_pages, 4096};
        assert(syscall_splice(LINUX_SYS_VMSPLICE, 1, (uintptr_t)&vector, 1, 0, 0, 0) == 4096);
        int64_t result = move(0, 4, 4096);
        if (mode == IO_WAIT) {
            assert(result == -EAGAIN && current->transfer_io && pins == 1 && !unpins);
            current = &tasks[1]; unsigned char byte;
            assert(task_pipe_read(&files[0], &byte, 1) == KERNEL_SYSCALL_BLOCKED);
            current = &tasks[0]; result = move(0, 4, 4096);
            assert(result == 4096 && tasks[1].state == TASK_READY && unpins == 1);
        } else assert(result == 17 && !current->transfer_io && !pending_bytes);
        assert(provider.offset == (uint64_t)result && accepted == result && !memcmp(sink, source, result));
        if (mode == IO_SHORT_WAIT) assert(drains == 1);
        assert(pipe_buffered(task_pipe_for_file(&files[0])) == 4096u - result); finish();
    }
}

/** @brief Return accepted read prefixes after a drain and preserve bytes on errors. */
static void provider_errors(void)
{
    for (int mode = IO_SHORT_WAIT; mode <= IO_DAEMON; ++mode) {
        reset(); provider_mode = mode; int64_t result = move(4, 1, 4096);
        assert(result == (mode == IO_SHORT_WAIT ? 17 : mode == IO_ERROR ? -EIO : -EAGAIN));
        assert(!current->transfer_io && !pending_bytes);
        assert(provider.offset == (mode == IO_SHORT_WAIT ? 17u : 0u));
        assert(pipe_buffered(task_pipe_for_file(&files[0])) == accepted); finish();
    }
}

/** @brief Cross-task cancellation drains callbacks before releasing owned pages. */
static void cancellation(void)
{
    reset(); provider_mode = IO_WAIT; assert(move(4, 1, 4096) == -EAGAIN);
    current = &tasks[1]; task_transfer_cancel(&tasks[0]);
    assert(drains == 1 && !provider.io_owner && !task_pipe_for_file(&files[1])->write_owner);
    assert(!task_pipe_write(&files[1], source, 0)); finish();
    reset(); provider_mode = IO_WAIT; struct iovec vector = {user_pages, 4096};
    assert(syscall_splice(LINUX_SYS_VMSPLICE, 1, (uintptr_t)&vector, 1, 0, 0, 0) == 4096);
    assert(move(0, 4, 4096) == -EAGAIN);
    current = &tasks[1]; task_transfer_cancel(&tasks[0]);
    assert(drains == 1 && !unpins && !task_pipe_for_file(&files[0])->read_owner);
    unsigned char out[4096]; assert(task_pipe_read(&files[0], out, 4096) == 4096 && !memcmp(out, source, 4096));
    assert(unpins == 1); finish();
}

/** @brief Allocation failures and preparation waits keep every owner balanced. */
static void allocation_and_preparation(void)
{
    for (int budget = 0; budget < 5; ++budget) {
        reset(); allocation_budget = budget; struct iovec vector = {user_pages, 8192};
        int64_t result = syscall_splice(LINUX_SYS_VMSPLICE, 1, (uintptr_t)&vector, 1, 0, 0, 0);
        assert(result == (budget < 3 ? -ENOMEM : budget == 3 ? 4096 : 8192));
        assert(!current->transfer_io); finish();
    }
    reset(); prepare_waits = 1; struct iovec vector = {user_pages, 4096};
    assert(syscall_splice(LINUX_SYS_VMSPLICE, 1, (uintptr_t)&vector, 1, 0, 0, 0) == KERNEL_SYSCALL_SWAP_CONTENDED);
    descriptors[1] = NULL;
    assert(syscall_splice(LINUX_SYS_VMSPLICE, 1, (uintptr_t)&vector, 1, 0, 0, 0) == 4096); finish();
}

/** @brief Flush waits avoid replay and tee references survive source destruction. */
static void sync_and_sharing(void)
{
    reset(); provider.flags |= LINUX_O_DSYNC; sync_waits = 1;
    assert(task_pipe_write(&files[1], source, 4096) == 4096);
    assert(move(0, 4, 4096) == -EAGAIN && current->transfer_io && provider_calls == 1);
    assert(move(0, 4, 4096) == 4096 && provider_calls == 1 && sync_calls == 2 && notifications == 2); finish();
    reset(); assert(task_pipe_write(&files[1], source, 4096) == 4096);
    assert(syscall_splice(LINUX_SYS_TEE, 0, 3, 4096, 0, 0, 0) == 4096);
    task_file_put(&files[0]); task_file_put(&files[1]);
    unsigned char out[4096]; assert(task_pipe_read(&files[2], out, 4096) == 4096 && !memcmp(out, source, 4096)); finish();
}

/** @brief Drain full-page callback ownership before unpin and notify interrupted progress once. */
static void full_page_and_interrupt(void)
{
    reset();
    struct iovec vector = {user_pages, 4096};
    assert(syscall_splice(LINUX_SYS_VMSPLICE, 1, (uintptr_t)&vector, 1, 0, 0, 0) == 4096);
    provider_mode = IO_ACCEPT_WAIT;
    assert(move(0, 4, 4096) == 4096 && drains == 1 && unpins == 1 && !pending_bytes);
    finish();
    reset();
    vector.iov_len = 8192;
    assert(syscall_splice(LINUX_SYS_VMSPLICE, 1, (uintptr_t)&vector, 1, 0, 0, 0) == 8192);
    notifications = 0;
    provider_mode = IO_SECOND_WAIT;
    assert(move(0, 4, 8192) == -EAGAIN && current->transfer_io && pending_bytes);
    assert(task_transfer_interrupt(current) == 4096 && drains == 1 && notifications == 2);
    task_transfer_cancel(current);
    assert(notifications == 2 && pins == 2 && unpins == 1);
    assert(pipe_buffered(task_pipe_for_file(&files[0])) == 4096);
    finish();
}

/** @brief Batch packet slices once and preserve the input on temporary allocation failure. */
static void packet_messages(void)
{
    for (int budget = -1; budget <= 1; budget += 2) {
        reset();
        provider.flags |= TASK_FILE_FLAG_SOCKET_UNIX;
        assert(task_pipe_write(&files[1], source, sizeof(source)) == sizeof(source));
        allocation_budget = budget;
        int64_t result = move(0, 4, sizeof(source));
        assert(result == (budget == 1 ? -ENOMEM : (int64_t)sizeof(source)));
        assert(!current->transfer_io && !provider.offset);
        assert(pipe_buffered(task_pipe_for_file(&files[0])) == (budget == 1 ? sizeof(source) : 0));
        assert(provider_calls == (budget == 1 ? 0u : 1u));
        if (budget == -1) assert(!memcmp(sink, source, sizeof(source)));
        finish();
    }
    for (int budget = 0; budget <= 2; ++budget) {
        reset();
        provider.flags |= TASK_FILE_FLAG_SOCKET_UNIX;
        allocation_budget = budget;
        int64_t result = move(4, 1, sizeof(source));
        assert(result == (budget < 2 ? -ENOMEM : (int64_t)sizeof(source)));
        assert(!current->transfer_io && !provider.offset);
        assert(provider_calls == (budget < 2 ? 0u : 1u));
        if (budget == 2) {
            unsigned char out[8192];
            assert(task_pipe_read(&files[0], out, sizeof(out)) == sizeof(out) && !memcmp(out, source, sizeof(out)));
        }
        finish();
    }
    reset();
    provider.flags |= TASK_FILE_FLAG_SOCKET_UNIX;
    socket_waits = 1;
    assert(move(4, 1, sizeof(source)) == KERNEL_SYSCALL_BLOCKED);
    assert(!provider_calls && !pipe_buffered(task_pipe_for_file(&files[0])));
    descriptors[4] = NULL;
    assert(move(4, 1, sizeof(source)) == sizeof(source) && provider_calls == 1);
    finish();
}

/** @brief Keep byte order, page references and resizing correct across unsigned ring wrap. */
static void ring_wrap(void)
{
    reset();
    struct task_pipe *pipe = task_pipe_for_file(&files[0]);
    pipe->head = pipe->tail = UINT32_MAX;
    assert(task_pipe_write(&files[1], source, sizeof(source)) == sizeof(source));
    assert(pipe->head == 1 && pipe->tail == UINT32_MAX);
    assert(syscall_splice(LINUX_SYS_TEE, 0, 3, sizeof(source), 0, 0, 0) == sizeof(source));
    assert(task_pipe_capacity(&files[1], true, 8192) == 8192);
    unsigned char out[8192];
    assert(task_pipe_read(&files[0], out, sizeof(out)) == sizeof(out) && !memcmp(out, source, sizeof(out)));
    assert(task_pipe_read(&files[2], out, sizeof(out)) == sizeof(out) && !memcmp(out, source, sizeof(out)));
    finish();
}

int main(void)
{
    kernel_objects_init(); read_wait_and_reuse(); write_wait_and_short(); provider_errors();
    cancellation(); allocation_and_preparation(); sync_and_sharing(); full_page_and_interrupt();
    packet_messages(); ring_wrap();
    puts("PASS production splice providers, short I/O, cancellation, FD reuse, allocation, pins and sync");
    return 0;
}
