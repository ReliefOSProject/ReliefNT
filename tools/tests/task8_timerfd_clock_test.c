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
    assert(created && created->clockid == clock && created->flags == flags);
    file.flags = TASK_FILE_FLAG_TIMERFD;
    current_tick = 100;
    clock_now = (struct linux_timespec){.tv_sec = 10, .tv_nsec = 250000000};
    struct linux_itimerspec input = {
        .it_value = {.tv_sec = 2},
        .it_interval = {.tv_nsec = 500000000},
    };
    struct linux_itimerspec output = {0};
    assert(!syscall_timerfd_settime(3, 0, (uintptr_t)&input, 0));
    assert(created->expiry_tick == 300 && created->interval_ticks == 50);
    assert(!syscall_timerfd_gettime(3, (uintptr_t)&output));
    assert(output.it_value.tv_sec == 2 && !output.it_value.tv_nsec);
    current_tick = 350;
    task_timerfd_update(created);
    assert(created->expirations == 2 && created->expiry_tick == 400);

    current_tick = 100;
    input = (struct linux_itimerspec){.it_value = {.tv_sec = 12}};
    last_clock = -1;
    assert(!syscall_timerfd_settime(3, TFD_TIMER_ABSTIME, (uintptr_t)&input, 0));
    assert(last_clock == clock && created->expiry_tick == 275);
    assert(!syscall_timerfd_gettime(3, (uintptr_t)&output));
    assert(output.it_value.tv_sec == 1 && output.it_value.tv_nsec == 750000000);
    assert(!created->interval_ticks && !created->expirations);

    input.it_value.tv_sec = 9;
    assert(!syscall_timerfd_settime(3, TFD_TIMER_ABSTIME, (uintptr_t)&input, 0));
    assert(created->expiry_tick == 101);
    current_tick = 101;
    task_timerfd_update(created);
    assert(!created->expiry_tick && created->expirations == 1);

    input = (struct linux_itimerspec){0};
    assert(!syscall_timerfd_settime(3, TFD_TIMER_ABSTIME, (uintptr_t)&input, 0));
    assert(!created->expiry_tick && !created->expirations);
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
    assert(heap_allocations == 3 && heap_frees == heap_allocations);
    puts("PASS timerfd clocks: BOOTTIME, MONOTONIC, REALTIME, expiry and disarm");
    return 0;
}
