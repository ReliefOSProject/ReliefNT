#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/object.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/wait.h>
#include <reliefnt/heap.h>
#include <reliefnt/permissions.h>
#include <reliefnt/pty.h>
#include <reliefnt/audio.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/netlink.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/serial.h>
#include <linux/poll.h>
#include <linux/epoll.h>
#include "../../kernel/syscall/internal.h"

/* Exercise the real AF_UNIX readiness publisher and real poll implementation. */
#include "../../kernel/syscall/ipc/socket.c"

static struct task current;
static struct kernel_object_table objects;
static uint64_t fake_ticks = 100;
static struct task_file *time_tick_writer;
static bool backend_readable;

void kernel_spin_init(struct kernel_spinlock *lock)
{
    lock->state = 0;
}

void kernel_spin_lock(struct kernel_spinlock *lock)
{
    while (__atomic_exchange_n(&lock->state, 1, __ATOMIC_ACQUIRE)) { }
}

void kernel_spin_unlock(struct kernel_spinlock *lock)
{
    __atomic_store_n(&lock->state, 0, __ATOMIC_RELEASE);
}

void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{
    *flags = 0;
    kernel_spin_lock(lock);
}

void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{
    (void)flags;
    kernel_spin_unlock(lock);
}

struct task *sched_current_task(void) { return &current; }
uint32_t sched_current_pid(void) { return current.pid; }
struct task *sched_find(uint32_t pid) { return pid == current.pid ? &current : NULL; }
uint64_t time_ticks(void)
{
    if (time_tick_writer) {
        struct task_file *writer = time_tick_writer;
        time_tick_writer = NULL;
        assert(task_socket_write(writer, "r", 1) == 1);
    }
    return fake_ticks;
}

uint64_t time_realtime_snapshot(struct linux_timespec *value)
{
    if (value) *value = (struct linux_timespec){0};
    return 0;
}

bool kernel_random_ready(void) { return false; }

int time_clock_get(int32_t id, struct linux_timespec *out)
{ assert(id == LINUX_CLOCK_REALTIME); *out = (struct linux_timespec){0}; return 0; }

void sched_sleep_current_until(uint64_t wake_tick)
{
    current.wake_tick = wake_tick;
    current.state = TASK_BLOCKED;
}

void sched_block_current(void) { current.state = TASK_BLOCKED; }

void sched_mark_ready(uint32_t pid)
{
    if (pid == current.pid && current.state == TASK_BLOCKED) {
        current.wake_tick = 0;
        current.state = TASK_READY;
    }
}

void sched_wake_interruptible(struct task *task)
{
    if (task && task->state == TASK_BLOCKED) {
        task->wake_tick = 0;
        task->state = TASK_READY;
    }
}

bool sched_try_wake_interruptible(struct task *task)
{
    if (!task || task->state != TASK_BLOCKED || task->vfork_child) return false;
    sched_wake_interruptible(task);
    return task->state == TASK_READY;
}

struct kernel_object_table *kernel_objects(void) { return &objects; }

void *kernel_malloc(size_t size) { return malloc(size); }
void kernel_free(void *pointer) { free(pointer); }

uint32_t kernel_object_insert(struct kernel_object_table *table, void *object,
                              enum kernel_object_type type)
{
    for (uint32_t i = 0; i < KERNEL_OBJECT_MAX; ++i) {
        if (table->objects[i]) continue;
        table->objects[i] = object;
        table->types[i] = (uint16_t)type;
        table->generations[i] = 1;
        return i + 1;
    }
    return KERNEL_HANDLE_INVALID;
}

void *kernel_object_lookup(struct kernel_object_table *table, uint32_t handle,
                           enum kernel_object_type type)
{
    if (!handle || handle > KERNEL_OBJECT_MAX ||
        table->types[handle - 1] != (uint16_t)type) return NULL;
    return table->objects[handle - 1];
}

int kernel_object_remove(struct kernel_object_table *table, uint32_t handle,
                         enum kernel_object_type type, void **removed)
{
    if (!handle || handle > KERNEL_OBJECT_MAX ||
        table->types[handle - 1] != (uint16_t)type) return -1;
    if (removed) *removed = table->objects[handle - 1];
    table->objects[handle - 1] = NULL;
    table->types[handle - 1] = 0;
    return 0;
}

void task_packet_release(struct task_file *file) { (void)file; }
void task_udp_release(struct task_file *file) { (void)file; }
void net_socket_release_fd(int32_t handle) { (void)handle; }
int storage_inode_put(struct storage_inode_ref *reference) { (void)reference; return 0; }
/* These socket/input fixture objects never hold a regular inode writer. */
void storage_inode_write_put(struct storage_inode_ref *inode){(void)inode;abort();}
void task_pipe_release(struct task_file *file) { (void)file; }
void task_shm_release(struct task_file *file) { (void)file; }
/* This fixture exercises poll readiness, not PTY aliases. */
uint32_t sched_task_pty_capacity(const struct task *task)
{ (void)task; return 0; }
struct task_pty_fd *sched_task_pty_at(struct task *task, uint32_t index)
{ (void)task; (void)index; return NULL; }
void drm_prime_file_close(struct task_file *file) { (void)file; }
void drm_file_close(struct task_file *file) { (void)file; }
uint32_t drm_file_poll(struct task_file *file, uint32_t events)
{ (void)file; (void)events; return 0; }
uint32_t drm_prime_file_poll(const struct task_file *file, uint32_t events)
{ (void)file; (void)events; return 0; }
int audio_device_close(struct task_file *file) { (void)file; return 0; }
int audio_control_close(struct task_file *file) { (void)file; return 0; }
int audio_mixer_close(struct task_file *file) { (void)file; return 0; }
int audio_timer_close(struct task_file *file) { (void)file; return 0; }
int audio_oss_close(struct task_file *file) { (void)file; return 0; }
void input_evdev_release(uint32_t device_kind, uint64_t grab_token)
{ (void)device_kind; (void)grab_token; }
/* No evdev or PTY ownership transfers are expected in this fixture. */
uint64_t input_evdev_event_generation_vt(uint32_t kind, uint64_t token,
                                        uint32_t vt)
{ (void)kind; (void)token; (void)vt; abort(); }
short task_netlink_poll(const struct task_file *file, short events)
{ assert(file->kind == TASK_FILE_KIND_NETLINK); return backend_readable ? events & POLLIN : 0; }
void task_netlink_release(struct task_file *file)
{ assert(file->kind == TASK_FILE_KIND_NETLINK); }
int pty_transfer_get(uint32_t pty_id, uint32_t endpoint)
{ (void)pty_id; (void)endpoint; abort(); }
int sched_task_pty_alloc(struct task *task, struct task_pty_fd **out)
{ (void)task; (void)out; abort(); }
/** @brief Verify cleanup of the fixture's socket, epoll and counter descriptions. */
void syscall_record_locks_release(struct task_file *file)
{
    assert((file->flags & (TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_EPOLL | TASK_FILE_FLAG_EVENTFD)) ||
           file->kind == TASK_FILE_KIND_SIGNALFD);
}
void pty_transfer_put(uint32_t pty_id, uint32_t endpoint) { (void)pty_id; (void)endpoint; }
void pty_reap_hungup(uint32_t pty_id) { (void)pty_id; }

bool user_range_writable(uint64_t pointer, uint64_t size)
{
    return !size || (pointer >= 4096 && size <= UINT64_MAX - pointer);
}

bool user_range_ok(uint64_t pointer, uint64_t size)
{
    return user_range_writable(pointer, size);
}

int user_range_readable(uint64_t pointer, uint64_t size)
{ return user_range_ok(pointer, size) ? 0 : -LINUX_EFAULT; }

struct task_file *task_descriptor_for_fd(struct task *task, int fd)
{
    return task && (fd >= 3 && fd <= 5) ? &task->files[fd - 3] : NULL;
}



uint32_t pty_vt_number(uint32_t pty_id) { (void)pty_id; return 1; }
int pty_is_hungup(uint32_t pty_id) { (void)pty_id; return 0; }
uint32_t pty_input_available(uint32_t pty_id) { (void)pty_id; return 0; }
bool pty_input_ready(uint32_t pty_id) { (void)pty_id; return false; }
bool serial_com1_available(void) { return false; }
bool serial_tx_writable(void) { return false; }
enum sched_pidfd_state sched_task_pidfd_state(const struct task_identity *identity, bool thread)
{
    /* This fixture opens AF_UNIX and input descriptions, never pidfds. */
    (void)identity; (void)thread;
    abort();
}
short pty_poll_endpoint(uint32_t pty_id, bool master)
{ (void)pty_id; (void)master; return POLLOUT | POLLWRNORM; }
short task_signalfd_poll(struct task *task, const struct task_file *file)
{ assert(task == &current && file->kind == TASK_FILE_KIND_SIGNALFD); return backend_readable ? POLLIN : 0; }
short task_pipe_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
short net_socket_poll_fd(int32_t handle, uint32_t owner, short events)
{ (void)handle; (void)owner; (void)events; return 0; }
short task_packet_poll(struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
short task_udp_poll(struct task_file *file, short events)
{ assert(file->kind == TASK_FILE_KIND_UDP); return backend_readable ? events & POLLIN : 0; }
int input_evdev_available_vt(uint32_t kind, uint64_t cursor, uint64_t grab_token,
                             uint32_t vt)
{ (void)kind; (void)cursor; (void)grab_token; (void)vt; return 0; }
short audio_mixer_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
short audio_device_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
short audio_oss_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
short audio_control_poll_file(const struct audio_control_file *file, short events)
{ (void)file; (void)events; return 0; }
short audio_timer_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }

static void setup_socketpair(struct unix_socket **reader_out,
                             struct unix_socket **writer_out)
{
    struct unix_socket *reader = unix_alloc(current.pid, SOCK_STREAM, current.net_ns);
    struct unix_socket *writer = unix_alloc(current.pid, SOCK_STREAM, current.net_ns);
    assert(reader && writer);
    reader->state = writer->state = UNIX_SOCKET_CONNECTED;
    reader->peer_handle = writer->handle;
    writer->peer_handle = reader->handle;
    current.files[0] = (struct task_file){
        .used = 1,
        .flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_UNIX | RELIEFOS_O_RDWR,
        .aux = reader->handle,
        .node = {.type = RELIEFOS_FS_TYPE_SOCKET},
    };
    *reader_out = reader;
    *writer_out = writer;
}

/** @brief Reproduce a broker's cached EPOLLOUT after a short write is drained. */
static void check_unix_write_edge(struct task_file *writer)
{
    struct task_epoll *epoll = kernel_malloc(sizeof(*epoll));
    assert(epoll);
    *epoll = (struct task_epoll){0};
    current.files[1] = (struct task_file){.used = 1, .flags = TASK_FILE_FLAG_EPOLL,
        .aux = (uintptr_t)epoll};

    /* Watch the writer on fd 3; use the other socket as a local read endpoint. */
    struct task_file receiver = current.files[0];
    current.files[0] = *writer;
    struct epoll_event interest = {.events = EPOLLIN | EPOLLOUT | EPOLLET, .data = 17};
    struct epoll_event event = {0};
    /* The empty instance must sleep until this control operation. */
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED && kernel_poll_wait_registered(&current));
    assert(!current.wake_tick);
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_UNIX, receiver.aux, POLLIN);
    assert(current.state == TASK_BLOCKED && kernel_poll_wait_registered(&current));
    assert(!syscall_epoll_ctl(4, EPOLL_CTL_ADD, 3, (uintptr_t)&interest));
    assert(current.state == TASK_READY && !current.waiting_queue);
    current.state = TASK_RUNNING;
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, 0) == 1 && event.events == EPOLLOUT);
    assert(!syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));

    /* A nonexclusive epoll must retain the generation handshake, but a
     * notification on the other endpoint cannot make this one ready. */
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED && kernel_poll_wait_registered(&current));
    assert(current.wake_tick == fake_ticks + 1);
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_UNIX, receiver.aux, POLLIN);
    assert(current.state == TASK_BLOCKED && kernel_poll_wait_registered(&current));
    assert(task_socket_write(&receiver, "d", 1) == 1);
    assert(current.state == TASK_READY && !current.waiting_queue);
    current.state = TASK_RUNNING;
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, -1) == 1);
    assert(event.events == (EPOLLIN | EPOLLOUT));
    char drained;
    assert(task_socket_read(writer, &drained, 1) == 1 && drained == 'd');
    assert(!syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));

    /* The send fits and no observer ever sees a full queue. A peer peek or a
     * partial read of one segment doesn't release its send capacity. */
    unsigned char bytes[2] = {0};
    assert(task_socket_write(writer, "ab", 2) == 2);
    assert(!syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));
    assert(unix_read_data(&receiver, bytes, 1, MSG_PEEK, NULL, NULL) == 1);
    assert(bytes[0] == 'a' && !syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));
    assert(task_socket_read(&receiver, bytes, 1) == 1 && bytes[0] == 'a');
    assert(!syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));
    assert(task_socket_write(writer, "c", 1) == 1);
    assert(task_socket_read(&receiver, bytes, 1) == 1 && bytes[0] == 'b');
    assert(task_epoll_poll_ready(&current, &current.files[1]));
    assert(task_epoll_poll_ready(&current, &current.files[1]));
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, 0) == 1 && event.events == EPOLLOUT);
    assert(!syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));

    assert(task_socket_read(&receiver, bytes, 1) == 1 && bytes[0] == 'c');
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, 0) == 1 && event.events == EPOLLOUT);
    assert(!syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));

    /* Linux reports the full current readiness mask when a source callback
     * queues an edge-triggered watch. A zero-byte send creates no new edge. */
    assert(task_socket_write(&receiver, "x", 1) == 1);
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, 0) == 1 &&
           event.events == (EPOLLIN | EPOLLOUT));
    assert(task_socket_write(writer, "", 0) == 0);
    assert(task_socket_read(writer, bytes, 1) == 1 && bytes[0] == 'x');
    assert(!syscall_epoll_wait(4, (uintptr_t)&event, 1, 0));

    assert(task_socket_write(writer, "close", 5) == 5);
    assert(!syscall_epoll_ctl(4, EPOLL_CTL_DEL, 3, 0));
    *writer = current.files[0];
    current.files[0] = (struct task_file){.used = 1, .flags = TASK_FILE_FLAG_EVENTFD};
    interest.events = EPOLLIN;
    assert(!syscall_epoll_ctl(4, EPOLL_CTL_ADD, 3, (uintptr_t)&interest));
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, 70) == KERNEL_SYSCALL_BLOCKED);
    assert(current.wake_tick == fake_ticks + 8 && current.state == TASK_BLOCKED);
    /* Registration promotes the descriptor. Writes notify the retained OFD. */
    struct task_file *counter = task_file_for_io(&current, 3);
    assert(counter && (counter->flags & TASK_FILE_FLAG_EVENTFD));
    counter->aux = 1;
    ++counter->eventfd_read_generation;
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_FILE, (uintptr_t)counter, POLLIN);
    assert(current.state == TASK_READY && !current.waiting_queue);
    current.state = TASK_RUNNING;
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, 70) == 1 && event.events == EPOLLIN);
    assert(!syscall_epoll_ctl(4, EPOLL_CTL_DEL, 3, 0));
    clear_task_file(&current.files[0]);
    clear_task_file(&current.files[1]);
    current.files[0] = receiver;
    puts("PASS AF_UNIX stream EPOLLOUT after peer drain, independent of EPOLLIN");
}

/** @brief Verify an unrelated epoll control publication does not resume UDP poll. */
static void check_scoped_udp_poll(void)
{
    struct pollfd request = {.fd = 4, .events = POLLIN};
    current.files[1] = (struct task_file){.used = 1, .kind = TASK_FILE_KIND_UDP,
        .flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_INET, .aux = 0x1234};

    assert(syscall_poll((uintptr_t)&request, 1, 70) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED && current.wake_tick == fake_ticks + 1);
    kernel_poll_recheck_source(KERNEL_POLL_SOURCE_EPOLL_CTL, 1);
    assert(current.state == TASK_BLOCKED && current.waiting_queue);

    /* Network ingress still publishes a broadcast after queuing the data. */
    backend_readable = true;
    kernel_poll_readiness_notify();
    assert(current.state == TASK_READY && !current.waiting_queue);
    current.state = TASK_RUNNING;
    assert(syscall_poll((uintptr_t)&request, 1, 70) == 1 && request.revents == POLLIN);
    backend_readable = false;
    clear_task_file(&current.files[1]);
}

/** @brief Do not infer a socket provider from a reused kind value alone. */
static void check_non_socket_poll_kind(void)
{
    struct pollfd request = {.fd = 4, .events = POLLPRI};
    /* Provider-private discriminator and payload; no network socket flag. */
    current.files[1] = (struct task_file){.used = 1, .kind = TASK_FILE_KIND_DRM_PRIME,
        .node.type = RELIEFOS_FS_TYPE_FILE, .aux = 0x1234};

    assert(syscall_poll((uintptr_t)&request, 1, 70) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED && current.waiting_queue);
    kernel_poll_recheck_source(KERNEL_POLL_SOURCE_EPOLL_CTL, 1);
    assert(current.state == TASK_READY && !current.waiting_queue);
    current.state = TASK_RUNNING;
    current.poll_deadline_ticks = 0;
    current.files[1] = (struct task_file){0};
}

/** @brief Check isolation and the existing delivery path for each epoll provider.
 * @param kind Netlink (broadcast ingress) or signalfd (periodic recheck).
 */
static void check_scoped_epoll(unsigned kind)
{
    struct task_file receiver = current.files[0];
    struct task_epoll *epoll = kernel_malloc(sizeof(*epoll));
    assert(epoll);
    *epoll = (struct task_epoll){0};
    kernel_wait_queue_init(&epoll->waiters);
    current.files[0] = (struct task_file){.used = 1, .kind = kind, .aux = 0x5678,
        .flags = kind == TASK_FILE_KIND_NETLINK
            ? TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_INET : 0};
    current.files[1] = (struct task_file){.used = 1, .flags = TASK_FILE_FLAG_EPOLL,
        .aux = (uintptr_t)epoll};

    struct epoll_event interest = {.events = EPOLLIN, .data = kind};
    struct epoll_event event = {0};
    assert(!syscall_epoll_ctl(4, EPOLL_CTL_ADD, 3, (uintptr_t)&interest));
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED && current.wake_tick == fake_ticks + 1);
    uintptr_t other_epoll = 1;
    while (kernel_poll_source_mask(KERNEL_POLL_SOURCE_EPOLL_CTL, other_epoll) ==
           kernel_poll_source_mask(KERNEL_POLL_SOURCE_EPOLL_CTL, (uintptr_t)epoll))
        ++other_epoll;
    kernel_poll_recheck_source(KERNEL_POLL_SOURCE_EPOLL_CTL, other_epoll);
    assert(current.state == TASK_BLOCKED && current.waiting_queue);

    backend_readable = true;
    if (kind == TASK_FILE_KIND_NETLINK) {
        kernel_poll_readiness_notify();
        assert(current.state == TASK_READY && !current.waiting_queue);
    } else {
        /* Model reaching the fallback deadline after a signal becomes pending. */
        fake_ticks = current.wake_tick;
    }
    current.state = TASK_RUNNING;
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, -1) == 1);
    assert(event.events == EPOLLIN && event.data == kind && !current.waiting_queue);
    backend_readable = false;
    clear_task_file(&current.files[0]);
    clear_task_file(&current.files[1]);
    current.files[0] = receiver;
}

/** @brief Verify the outer epoll wakes on an inner control or provider event,
 * but not on an unrelated interest list change. */
static void check_nested_epoll_wake_scope(void)
{
    struct task_file receiver = current.files[0];
    struct task_epoll *inner = kernel_malloc(sizeof(*inner));
    struct task_epoll *outer = kernel_malloc(sizeof(*outer));
    assert(inner && outer);
    *inner = (struct task_epoll){0};
    *outer = (struct task_epoll){0};
    kernel_wait_queue_init(&inner->waiters);
    kernel_wait_queue_init(&outer->waiters);
    current.files[0] = (struct task_file){.used = 1, .flags = TASK_FILE_FLAG_EVENTFD};
    current.files[1] = (struct task_file){.used = 1, .flags = TASK_FILE_FLAG_EPOLL,
        .aux = (uintptr_t)inner};
    current.files[2] = (struct task_file){.used = 1, .flags = TASK_FILE_FLAG_EPOLL,
        .aux = (uintptr_t)outer};

    struct epoll_event interest = {.events = EPOLLIN, .data = 42};
    struct epoll_event event = {0};
    assert(!syscall_epoll_ctl(5, EPOLL_CTL_ADD, 4, (uintptr_t)&interest));
    assert(syscall_epoll_wait(5, (uintptr_t)&event, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED && current.waiting_queue);
    uint32_t epoll_mask = kernel_poll_source_mask(KERNEL_POLL_SOURCE_EPOLL_CTL, (uintptr_t)inner) |
                          kernel_poll_source_mask(KERNEL_POLL_SOURCE_EPOLL_CTL, (uintptr_t)outer);
    uintptr_t unrelated = 1;
    while (kernel_poll_source_mask(KERNEL_POLL_SOURCE_EPOLL_CTL, unrelated) & epoll_mask)
        ++unrelated;
    kernel_poll_recheck_source(KERNEL_POLL_SOURCE_EPOLL_CTL, unrelated);
    assert(current.state == TASK_BLOCKED && current.waiting_queue);

    /* A concurrent inner ADD makes a pre-ready eventfd visible to the outer
     * wait. The outer scan observes the ready watch without consuming it. */
    current.files[0].aux = 1;
    interest.data = 43;
    assert(!syscall_epoll_ctl(4, EPOLL_CTL_ADD, 3, (uintptr_t)&interest));
    assert(current.state == TASK_READY && !current.waiting_queue);
    current.state = TASK_RUNNING;
    assert(syscall_epoll_wait(5, (uintptr_t)&event, 1, -1) == 1 && event.data == 42);
    assert(syscall_epoll_wait(4, (uintptr_t)&event, 1, 0) == 1 && event.data == 43);

    struct task_file *counter = task_file_for_io(&current, 3);
    assert(counter);
    counter->aux = 0;
    assert(syscall_epoll_wait(5, (uintptr_t)&event, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED && current.waiting_queue);
    counter->aux = 1;
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_FILE, (uintptr_t)counter, POLLIN);
    assert(current.state == TASK_READY && !current.waiting_queue);
    current.state = TASK_RUNNING;
    assert(syscall_epoll_wait(5, (uintptr_t)&event, 1, -1) == 1 && event.data == 42);

    clear_task_file(&current.files[2]);
    clear_task_file(&current.files[1]);
    clear_task_file(&current.files[0]);
    current.files[0] = receiver;
    puts("PASS nested epoll control and provider wake routing");
}

int main(void)
{
    struct unix_socket *reader, *writer;
    struct task_file writer_file;
    struct pollfd request = {.fd = 3, .events = POLLIN};

    current = (struct task){
        .kind = TASK_KIND_USER,
        .pid = 17,
        .tgid = 17,
        .state = TASK_RUNNING,
    };
    current.limits.nofile.rlim_cur = 64;
    setup_socketpair(&reader, &writer);
    writer_file = (struct task_file){
        .used = 1,
        .flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_UNIX | RELIEFOS_O_RDWR,
        .aux = writer->handle,
        .node = {.type = RELIEFOS_FS_TYPE_SOCKET},
    };

    /* Publish a real peer write between the descriptor scan and queue arm.
     * The generation handshake must return for an immediate retry without
     * sleeping, even though the poll task was not queued at publication time. */
    time_tick_writer = &writer_file;
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_RUNNING);
    assert(current.waiting_queue == NULL);
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, -1) == 1);
    assert(request.revents & POLLIN);
    char consumed;
    assert(task_socket_read(&current.files[0], &consumed, 1) == 1 && consumed == 'r');
    request.revents = 0;

    /* No tick advances while the peer publishes data. A poll waiter must be
     * made runnable by the real socket wake path before its 10 ms backstop. */
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(current.state == TASK_BLOCKED);
    assert(current.wake_tick == fake_ticks + 1);
    assert(kernel_poll_wait_registered(&current));
    /* A write to a different socket must not reschedule this waiter. */
    kernel_poll_readiness_notify_source(KERNEL_POLL_SOURCE_UNIX, writer->handle, POLLIN);
    assert(current.state == TASK_BLOCKED && kernel_poll_wait_registered(&current));
    assert(task_socket_write(&writer_file, "x", 1) == 1);
    assert(fake_ticks == 100);
    assert(current.state == TASK_READY);
    assert(current.waiting_queue == NULL);

    current.state = TASK_RUNNING;
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, -1) == 1);
    assert(request.revents & POLLIN);

    /* A readiness publication must not turn a stopped polling task runnable. */
    assert(task_socket_read(&current.files[0], &consumed, 1) == 1);
    request.revents = 0;
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    assert(kernel_poll_wait_registered(&current));
    current.state = TASK_STOPPED;
    assert(task_socket_write(&writer_file, "y", 1) == 1);
    assert(current.state == TASK_STOPPED);
    assert(current.waiting_queue == NULL);
    current.state = TASK_RUNNING; /* model an independent SIGCONT */
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, -1) == 1);
    assert(request.revents & POLLIN);

    assert(task_socket_read(&current.files[0], &consumed, 1) == 1);
    request.revents = 0;
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, -1) == KERNEL_SYSCALL_BLOCKED);
    current.state = TASK_EXITED;
    kernel_poll_readiness_notify();
    assert(current.state == TASK_EXITED);
    assert(current.waiting_queue == NULL);
    assert(!kernel_poll_wait_registered(&current));
    current.state = TASK_RUNNING;
    current.poll_deadline_ticks = 0;
    assert(syscall_poll(0, 0, 20) == -RELIEFOS_EAGAIN);
    assert(current.state == TASK_RUNNING);
    assert(!kernel_poll_wait_registered(&current));

    /* Repeated backstop rescans must retain the original finite deadline,
     * rather than extending it every time the task re-enters the syscall. */
    current.poll_deadline_ticks = 0;
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, 20) == KERNEL_SYSCALL_BLOCKED);
    assert(current.poll_deadline_ticks == 103); /* existing tick rounding */
    fake_ticks = 101;
    current.state = TASK_RUNNING; /* model the timer backstop selecting us */
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, 20) == KERNEL_SYSCALL_BLOCKED);
    assert(current.poll_deadline_ticks == 103);
    fake_ticks = 103;
    current.state = TASK_RUNNING;
    assert(syscall_poll((uint64_t)(uintptr_t)&request, 1, 20) == 0);
    assert(!current.poll_deadline_ticks && !current.waiting_queue);
    assert(!kernel_poll_wait_registered(&current));
    check_unix_write_edge(&writer_file);
    check_scoped_udp_poll();
    check_non_socket_poll_kind();
    check_scoped_epoll(TASK_FILE_KIND_NETLINK);
    check_scoped_epoll(TASK_FILE_KIND_SIGNALFD);
    puts("PASS UDP, netlink and signalfd wait isolation and readiness");
    check_nested_epoll_wake_scope();
    clear_task_file(&current.files[0]);
    clear_task_file(&writer_file);
    puts("PASS poll readiness wake, stopped/exited cleanup, finite timeout, and nfds=0 fallback");
    return 0;
}

/* Real counted UNIX address parsing runs in this fixture. Only filesystem
 * endpoint resolution is outside its scope and must abort if ever reached;
 * actual inode/DAC/bind cases live in mount_backend_test and the native probe. */
int syscall_unix_path(struct vfs_namespace *ns,struct task *task,const char *name,
                          bool create,struct vfs_path *out)
{ (void)ns;(void)task;(void)name;(void)create;(void)out;abort(); }

#include "block_description_fixture.h"
