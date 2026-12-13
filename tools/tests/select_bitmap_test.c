/* Host fixture for the production raw select implementation and fd bitmaps. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../kernel/syscall/event/poll.c"
#include "modules/kmsg.h"

#define TEST_FD_MAX 4096u
#define HIGH_READY_FD 1100u
#define HIGH_WORDS ((HIGH_READY_FD + 1u + 63u) / 64u)

static struct task current;
static struct task_file files[TEST_FD_MAX];
static int allocation_budget = -1;

struct fixture_mount_view {
    uint64_t generation;
    uint64_t seen;
};

bool vfs_file_poll(struct vfs_open_file *file, short events, bool consume,
                   uint64_t *generation, short *ready)
{
    if (!file) return false;
    struct fixture_mount_view *view = (struct fixture_mount_view *)file;
    if (generation) *generation = view->generation;
    *ready = events & (POLLIN | POLLRDNORM);
    if (view->seen != view->generation) {
        *ready |= POLLERR | (events & POLLPRI);
        if (consume) view->seen = view->generation;
    }
    return true;
}

struct task *sched_current_task(void) { return &current; }

struct task_file *task_file_for_fd(struct task *task, int fd)
{
    (void)task;
    if (fd < 0 || (uint32_t)fd >= TEST_FD_MAX || !files[fd].used) return NULL;
    return &files[fd];
}

struct task_file *task_file_for_io(struct task *task, int fd)
{
    return task_file_for_fd(task, fd);
}

/* This fixture covers select bitmaps and contains no epoll descriptors. */
bool task_epoll_poll_ready(struct task *task, struct task_file *file)
{
    (void)task;
    (void)file;
    abort();
}

struct task_pty_fd *task_pty_fd_for_fd(struct task *task, int fd)
{
    (void)task;
    (void)fd;
    return NULL;
}

struct task_pty_fd *task_pty_endpoint_for_fd(struct task *task, int fd)
{
    (void)task;
    (void)fd;
    return NULL;
}

struct task_pty_fd *task_pty_for_io(struct task *task, int fd)
{
    return task_pty_endpoint_for_fd(task, fd);
}

int task_pty_stream_for_fd(struct task *task, int fd)
{
    (void)task;
    (void)fd;
    return -1;
}

bool user_range_ok(uint64_t address, uint64_t length)
{
    return address != 0 && length != 0;
}

bool user_range_writable(uint64_t address, uint64_t length)
{
    return user_range_ok(address, length);
}

void *kernel_malloc(size_t size)
{
    if (allocation_budget == 0) return NULL;
    if (allocation_budget > 0) --allocation_budget;
    return malloc(size);
}

void kernel_free(void *pointer) { free(pointer); }

uint64_t time_ticks(void) { return 100; }
uint64_t kernel_poll_readiness_generation(void) { return 0; }
void kernel_poll_wait_remove(struct task *task) { (void)task; }
/** @brief Accept the selection's conservative interest mask in the host stub. */
int kernel_poll_wait_current_masked(uint64_t generation, uint64_t wake_tick, uint32_t mask)
{ (void)generation; (void)wake_tick; (void)mask; return 1; }

short task_signalfd_poll(struct task *task, const struct task_file *file)
{ (void)task; (void)file; return 0; }
short task_pidfd_poll(const struct task_file *file)
{ (void)file; assert(!"unexpected pidfd"); return 0; }
short task_pipe_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
short task_socket_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
short task_inet_poll(const struct task_file *file, short events)
{ (void)file; (void)events; return 0; }
void task_timerfd_update(struct task_timerfd *timer) { (void)timer; }
/* Select fixture has no character providers; generic routing is tested
 * elsewhere, so reaching a provider here must fail instead of faking readiness. */
short character_file_poll(struct character_file *handle,struct task_file *file,short events)
{(void)handle;(void)file;(void)events;assert(!"unexpected character provider");return 0;}
void task_evdev_bind_vt(struct task *task, struct task_file *file)
{ (void)task; (void)file; }
int input_evdev_available_vt(uint32_t device_kind, uint64_t cursor,
                             uint64_t grab_token, uint32_t vt)
{ (void)device_kind; (void)cursor; (void)grab_token; (void)vt; return 0; }
int task_device_is(const struct task_file *file, uint32_t kind)
{ (void)file; (void)kind; return 0; }
bool kernel_random_ready(void) { assert(!"unexpected random device"); return false; }
int file_can_read(const struct task_file *file) { (void)file; return 1; }
int file_can_write(const struct task_file *file) { (void)file; return 1; }
int pty_is_hungup(uint32_t pty_id) { (void)pty_id; return 0; }
uint32_t pty_input_available(uint32_t pty_id) { (void)pty_id; return 0; }
bool pty_input_ready(uint32_t pty_id) { (void)pty_id; return false; }
short pty_poll_endpoint(uint32_t pty_id, bool master)
{ (void)pty_id; (void)master; return POLLOUT | POLLWRNORM; }

static void set_readable_file(uint32_t fd)
{
    files[fd] = (struct task_file){
        .used = 1,
        .node = {.type = RELIEFOS_FS_TYPE_FILE},
    };
}

/** @brief Check production poll dispatch and non-consuming provider probes. */
static void test_mount_view_poll(void)
{
    struct fixture_mount_view view = {.generation = 2, .seen = 1};
    struct pollfd descriptor = {.fd = 6, .events = POLLIN | POLLPRI};
    set_readable_file(6);
    files[6].provider_file = (struct vfs_open_file *)&view;
    assert(syscall_poll_probe(&current, &descriptor, 1, 0, 0) == 1);
    assert(descriptor.revents == (POLLIN | POLLPRI | POLLERR) && view.seen == 1);
    assert(syscall_poll_impl(&current, &descriptor, 1, 0, 0) == 1);
    assert(descriptor.revents == (POLLIN | POLLPRI | POLLERR) && view.seen == 2);
    assert(syscall_poll_impl(&current, &descriptor, 1, 0, 0) == 1);
    assert(descriptor.revents == POLLIN);
    files[6] = (struct task_file){0};
}

static int test_high_descriptor_bitmap(void)
{
    uint64_t read_set[HIGH_WORDS] = {0};
    read_set[HIGH_READY_FD >> 6] |= UINT64_C(1) << (HIGH_READY_FD & 63u);
    set_readable_file(HIGH_READY_FD);

    int64_t result = syscall_select_common(HIGH_READY_FD + 1u,
        (uint64_t)(uintptr_t)read_set, 0, 0, 0, false);
    if (result != 1 ||
        read_set[HIGH_READY_FD >> 6] !=
            (UINT64_C(1) << (HIGH_READY_FD & 63u))) {
        fprintf(stderr, "FAIL: raw select rejected ready fd %u (result=%lld)\n",
                HIGH_READY_FD, (long long)result);
        return 1;
    }
    return 0;
}

static int test_error_preserves_masks(void)
{
    uint64_t read_set = (UINT64_C(1) << 5) | (UINT64_C(1) << 9);
    const uint64_t original = read_set;
    set_readable_file(5);

    int64_t result = syscall_select_common(10, (uint64_t)(uintptr_t)&read_set,
                                           0, 0, 0, false);
    if (result != -RELIEFOS_EBADF || read_set != original) {
        fprintf(stderr,
                "FAIL: select error changed fd mask (result=%lld mask=0x%llx)\n",
                (long long)result, (unsigned long long)read_set);
        return 1;
    }
    return 0;
}

static int test_allocation_failure_preserves_masks(void)
{
    uint64_t read_set = UINT64_C(1) << 5;
    const uint64_t original = read_set;
    set_readable_file(5);
    allocation_budget = 1;

    int64_t result = syscall_select_common(6, (uint64_t)(uintptr_t)&read_set,
                                           0, 0, 0, false);
    allocation_budget = -1;
    if (result != -RELIEFOS_ENOMEM || read_set != original) {
        fprintf(stderr,
                "FAIL: select allocation error changed fd mask (result=%lld mask=0x%llx)\n",
                (long long)result, (unsigned long long)read_set);
        return 1;
    }
    return 0;
}

static int test_nofile_bound_and_signed_overflow(void)
{
    current.limits.nofile.rlim_cur = HIGH_READY_FD;
    int64_t over_limit = syscall_select_common(HIGH_READY_FD + 1u, 0, 0, 0, 0, false);
    int64_t signed_overflow = syscall_select_common(UINT64_MAX, 0, 0, 0, 0, false);
    current.limits.nofile.rlim_cur = TEST_FD_MAX;
    if (over_limit != -RELIEFOS_EINVAL || signed_overflow != -RELIEFOS_EINVAL) {
        fprintf(stderr,
                "FAIL: select nfds limits returned %lld and %lld\n",
                (long long)over_limit, (long long)signed_overflow);
        return 1;
    }
    return 0;
}

static int test_ppoll_signal_mask(void)
{
    uint64_t original_mask = 1ULL << 9;
    uint64_t signal_mask = 0;
    struct linux_timespec timeout = {0};
    struct pollfd descriptor = {.fd = 5, .events = POLLIN};
    current.blocked_signals = original_mask;
    set_readable_file(5);
    assert(syscall_ppoll((uintptr_t)&descriptor, 1, (uintptr_t)&timeout,
                         (uintptr_t)&signal_mask, sizeof(signal_mask)) == 1);
    assert(descriptor.revents == POLLIN && !current.sigsuspend_active &&
           current.blocked_signals == original_mask);
    signal_mask = UINT64_MAX;
    descriptor.fd = -1;
    timeout.tv_sec = 1;
    assert(syscall_ppoll((uintptr_t)&descriptor, 1, (uintptr_t)&timeout,
                         (uintptr_t)&signal_mask, sizeof(signal_mask)) == KERNEL_SYSCALL_BLOCKED);
    uint64_t temporary_mask = UINT64_MAX & ~((1ULL << 8) | (1ULL << 18));
    assert(current.sigsuspend_active && current.blocked_signals == temporary_mask &&
           current.sigsuspend_saved_mask == original_mask);
    signal_mask = 0;
    assert(syscall_ppoll((uintptr_t)&descriptor, 1, (uintptr_t)&timeout,
                         (uintptr_t)&signal_mask, sizeof(signal_mask)) == KERNEL_SYSCALL_BLOCKED);
    assert(current.blocked_signals == temporary_mask &&
           current.sigsuspend_saved_mask == original_mask);
    current.poll_deadline_ticks = time_ticks();
    assert(syscall_ppoll((uintptr_t)&descriptor, 1, (uintptr_t)&timeout,
                         (uintptr_t)&signal_mask, sizeof(signal_mask)) == 0);
    assert(!current.sigsuspend_active && current.blocked_signals == original_mask);
    assert(syscall_ppoll(0, 1, 0, (uintptr_t)&signal_mask,
                         sizeof(signal_mask)) == -RELIEFOS_EFAULT);
    assert(!current.sigsuspend_active && current.blocked_signals == original_mask);
    return 0;
}

int main(void)
{
    memset(&current, 0, sizeof(current));
    current.pid = 1;
    current.kind = TASK_KIND_USER;
    current.limits.nofile.rlim_cur = TEST_FD_MAX;

    test_mount_view_poll();
    if (test_high_descriptor_bitmap()) return 1;
    if (test_error_preserves_masks()) return 1;
    if (test_allocation_failure_preserves_masks()) return 1;
    if (test_nofile_bound_and_signed_overflow()) return 1;
    if (test_ppoll_signal_mask()) return 1;
    puts("PASS raw select: fd 1100, RLIMIT bound, error and allocation mask preservation");
    return 0;
}
