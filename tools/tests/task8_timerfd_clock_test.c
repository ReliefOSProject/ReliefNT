/* SPDX-License-Identifier: Apache-2.0 */
/** @file
 * @brief Exercise timerfd clock selection, expiry and absolute disarming.
 * The real timerfd syscalls use controlled time, allocation and FD boundaries.
 */
#define main task8_inherited_timerfd_user_main
#include "task8_timerfd_user_test.c"
#undef main
#include <stdlib.h>

static unsigned heap_allocations, heap_frees;

void *kernel_malloc(size_t size)
{
    void *result = malloc(size);
    if (result) ++heap_allocations;
    return result;
}

void kernel_free(void *pointer)
{
    if (pointer) ++heap_frees;
    free(pointer);
}

/** @brief Check relative and absolute timers against the selected clock. */
static void check_clock(int32_t clock)
{
    uint32_t flags = TFD_CLOEXEC | TFD_NONBLOCK;
    assert(syscall_timerfd_create(clock, flags) == 3);
    struct task_timerfd *created = (void *)(uintptr_t)file.aux;
    assert(created && created->clockid == clock && created->settime_flags == 0);
    file.flags = TASK_FILE_FLAG_TIMERFD;
    current_tick = 100;
    clock_now = (struct linux_timespec){.tv_sec = 10, .tv_nsec = 250000000};
    struct linux_itimerspec input = {
        .it_value = {.tv_sec = 2},
        .it_interval = {.tv_nsec = 500000000},
    };
    struct linux_itimerspec output = {0};
    assert(!syscall_timerfd_settime(3, 0, (uintptr_t)&input, 0));
    assert(created->expiry_ns == 12250000000ULL && created->interval_ns == 500000000);
    assert(!syscall_timerfd_gettime(3, (uintptr_t)&output));
    assert(output.it_value.tv_sec == 2 && !output.it_value.tv_nsec);
    clock_now.tv_sec = 12;
    clock_now.tv_nsec = 760000000;
    uint64_t count;
    assert(task_timerfd_take(created, &count) == 8 && count == 2);
    assert(created->expiry_ns == 13250000000ULL);

    clock_now = (struct linux_timespec){.tv_sec = 10, .tv_nsec = 250000000};
    input = (struct linux_itimerspec){.it_value = {.tv_sec = 12}};
    last_clock = -1;
    assert(!syscall_timerfd_settime(3, TFD_TIMER_ABSTIME, (uintptr_t)&input, 0));
    assert(last_clock == clock && created->expiry_ns == 12000000000ULL);
    assert(!syscall_timerfd_gettime(3, (uintptr_t)&output));
    assert(output.it_value.tv_sec == 1 && output.it_value.tv_nsec == 750000000);
    assert(!created->interval_ns && !created->expirations);

    input.it_value.tv_sec = 9;
    assert(!syscall_timerfd_settime(3, TFD_TIMER_ABSTIME, (uintptr_t)&input, 0));
    task_timerfd_update(created);
    assert(created->expirations == 1 && created->expired);
    assert(task_timerfd_take(created, &count) == 8 && count == 1);
    assert(!created->expiry_ns);

    input = (struct linux_itimerspec){0};
    assert(!syscall_timerfd_settime(3, TFD_TIMER_ABSTIME, (uintptr_t)&input, 0));
    assert(!created->expiry_ns && !created->expirations);
    kernel_free(created);
    file = (struct task_file){0};
}

/** @brief Confirm that a realtime step survives gettime and is consumed once. */
static void check_clock_step(void)
{
    assert(syscall_timerfd_create(LINUX_CLOCK_REALTIME, TFD_NONBLOCK) == 3);
    struct task_timerfd *created = (void *)(uintptr_t)file.aux;
    file.flags = TASK_FILE_FLAG_TIMERFD;
    clock_now = (struct linux_timespec){.tv_sec = 100};
    struct linux_itimerspec input = {.it_value = {.tv_sec = 150}}, output;
    uint32_t flags = TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET;
    assert(!syscall_timerfd_settime(3, flags, (uintptr_t)&input, 0));
    clock_now.tv_sec += 10;
    ++clock_sequence;
    task_timerfd_update(created);
    assert(created->canceled && created->event_generation == 1);
    assert(!syscall_timerfd_gettime(3, (uintptr_t)&output));
    assert(output.it_value.tv_sec == 40 && created->canceled);
    uint64_t count;
    assert(task_timerfd_take(created, &count) == -LINUX_ECANCELED);
    assert(task_timerfd_take(created, &count) == -LINUX_EAGAIN);
    clock_now.tv_sec -= 20;
    ++clock_sequence;
    input.it_value.tv_sec = 110;
    assert(syscall_timerfd_settime(3, flags, (uintptr_t)&input, 0) == -LINUX_ECANCELED);
    assert(!syscall_timerfd_gettime(3, (uintptr_t)&output));
    assert(output.it_value.tv_sec == 20);
    assert(task_timerfd_take(created, &count) == -LINUX_EAGAIN);
    kernel_free(created);
    file = (struct task_file){0};
}

int main(void)
{
    current.kind = TASK_KIND_USER;
    check_clock(LINUX_CLOCK_BOOTTIME);
    check_clock(LINUX_CLOCK_MONOTONIC);
    check_clock(LINUX_CLOCK_REALTIME);
    assert(syscall_timerfd_create(LINUX_CLOCK_MONOTONIC_RAW, 0) == -RELIEFOS_EINVAL);
    assert(syscall_timerfd_create(UINT64_MAX, 0) == -RELIEFOS_EINVAL);
    assert(syscall_timerfd_create(LINUX_CLOCK_BOOTTIME, 1) == -RELIEFOS_EINVAL);
    check_clock_step();
    assert(heap_allocations == 4 && heap_frees == heap_allocations);
    puts("PASS timerfd clocks: BOOTTIME, MONOTONIC, REALTIME, expiry and disarm");
    return 0;
}
