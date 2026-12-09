/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include "modules/scheduler.h"

uint32_t smp_current_cpu(void) { return 0; }
uint32_t smp_cpu_count(void) { return 1; }
bool smp_cpu_online(uint32_t cpu) { return cpu == 0; }
uint64_t time_uptime_us(void) { return 10000; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ assert(!lock->state); lock->state = 1; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)flags; assert(lock->state); lock->state = 0; }

int main(void)
{
    struct task caller = {.pid = 1, .kind = TASK_KIND_USER, .state = TASK_RUNNING,
        .uid = 1000, .euid = 1000};
    struct task target = {.pid = 2, .kind = TASK_KIND_USER, .state = TASK_READY,
        .uid = 1000, .euid = 1000};
    struct sched_attr attr = {.sched_policy = SCHED_BATCH};
    assert(sched_task_policy_set(&target, &caller, &attr, false) == 0);
    assert(target.sched_policy == SCHED_BATCH);
    attr.sched_priority = 1;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_EINVAL);
    attr.sched_priority = 0;
    attr.sched_nice = -1;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_EPERM);
    target.limits.nice.rlim_cur = 21;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == 0);
    target.uid = target.euid = 2000;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_EPERM);
    caller.cap_effective = 1ULL << CAP_SYS_NICE;
    attr.sched_flags = SCHED_FLAG_RESET_ON_FORK;
    attr.sched_runtime = 1;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == 0);
    assert(target.fair.slice_ns == 100000 && target.sched_reset_on_fork);
    struct task child = {0};
    task_inherit_sched(&child, &target);
    assert(child.sched_policy == SCHED_BATCH && child.priority == 0 &&
        !child.sched_reset_on_fork && !child.fair.slice_ns);
    target.sched_reset_on_fork = false;
    task_inherit_sched(&child, &target);
    assert(child.priority == -1 && child.fair.slice_ns == 100000);
    target.uid = target.euid = 1000;
    target.sched_reset_on_fork = true;
    caller.cap_effective = 0;
    attr.sched_flags = 0;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_EPERM);
    attr.sched_flags = SCHED_FLAG_KEEP_ALL;
    attr.sched_policy = SCHED_FIFO;
    attr.sched_priority = 99;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_EINVAL);
    attr.sched_priority = 0;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == 0);
    assert(target.sched_policy == SCHED_BATCH && target.priority == -1 &&
        target.sched_reset_on_fork && target.fair.slice_ns == 100000);
    attr.sched_flags = SCHED_FLAG_KEEP_PARAMS | SCHED_FLAG_RESET_ON_FORK;
    attr.sched_policy = SCHED_OTHER;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == 0);
    assert(target.sched_policy == SCHED_BATCH);
    attr.sched_flags = SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_UTIL_CLAMP_MIN;
    attr.sched_priority = 0;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_EOPNOTSUPP);
    assert(sched_task_policy_get(&target, &attr) == 0);
    assert(attr.sched_policy == SCHED_BATCH && attr.sched_runtime == 100000 &&
        attr.sched_nice == -1 && attr.sched_flags == SCHED_FLAG_RESET_ON_FORK);
    struct linux_timespec interval;
    assert(sched_task_rr_interval_get(&target, &interval) == 0);
    assert(interval.tv_sec == 0 && interval.tv_nsec == 0);
    struct eevdf_queue queue = {.load = 1024};
    struct eevdf_node node = {.queue = &queue};
    target.fair.node = &node;
    target.fair.slice_ns = 100000000;
    assert(sched_task_rr_interval_get(&target, &interval) == 0);
    uint64_t tick_ns = 1000000000ULL / RELIEFNT_TICK_HZ;
    assert(interval.tv_sec == 0 &&
        interval.tv_nsec == (int64_t)(100000000 / tick_ns * tick_ns));
    attr.sched_flags = 1ULL << 63;
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_EINVAL);
    target.state = TASK_EXITED;
    target.flags = TASK_FLAG_WAITABLE_CHILD;
    assert(sched_task_policy_get(&target, &attr) == 0);
    target.flags = 0;
    assert(sched_task_policy_get(&target, &attr) == -LINUX_ESRCH);
    assert(sched_task_policy_set(&target, &caller, &attr, false) == -LINUX_ESRCH);
    puts("PASS scheduler policy permissions, parameters, inheritance and zombie visibility");
}
