#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "modules/scheduler.h"
#include "sysv_shm_fixture_stubs.h"

/* The private task layout grows independently of EEVDF. The scheduler tree
 * requires a stable embedded entity and a node outside the copied task prefix;
 * architecture return stubs access frames/CR3 through scheduler accessors. */
_Static_assert(sizeof(((struct task *)0)->fair) == 64, "task fair size changed");
_Static_assert(__builtin_offsetof(struct sched_task_object, fair_node) == sizeof(struct task),
               "EEVDF node must remain outside the copied task prefix");

static uint32_t fake_cpu;
static uint64_t fake_time;
static bool fail_kernel_allocation;
static uint32_t kernel_cr3_loads;
uint32_t smp_current_cpu(void) { return fake_cpu; }
uint32_t smp_cpu_count(void) { return 2; }
static bool offline_ap;
bool smp_cpu_online(uint32_t cpu) { return cpu < 2 && !(cpu == 1 && offline_ap); }
uint64_t paging_kernel_cr3(void) { return 0x1000; }
void paging_load_cr3(uint64_t cr3)
{
    assert(cr3 == 0x1000);
    ++kernel_cr3_loads;
    struct task *old = sched_find(current_pid[fake_cpu]);
    if (old && old->pid) assert(old->running_cpu == fake_cpu);
}
void console_log(enum console_log_level level, const char *fmt, ...)
{ (void)level; (void)fmt; }
uint64_t time_uptime_us(void) { return fake_time; }
/** @brief Reject a clock query outside the fixture's scheduler time source. */
int time_clock_get(int32_t clock, struct linux_timespec *value)
{ (void)clock; (void)value; abort(); }
/** @brief Reject signal delivery when the fixture has no armed timers. */
bool kernel_signal_default_ignored(int signal_number)
{ (void)signal_number; abort(); }
/** @brief Reject a timer notification when the fixture has no armed timers. */
void kernel_signal_timer_queue(struct task *task, bool process,
                                struct kernel_sigqueue_entry *entry, uint64_t expirations)
{ (void)task; (void)process; (void)entry; (void)expirations; abort(); }
void kernel_spin_init(struct kernel_spinlock *lock)
{ *lock = (struct kernel_spinlock)KERNEL_SPINLOCK_INIT; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ (void)lock; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)lock; (void)flags; }
int kernel_signal_fatal_pending(const struct task *task) { (void)task; return 0; }
int kernel_signal_enqueue(struct task *task, bool process, int signal_number,
                          const struct linux_siginfo *info)
{ (void)task; (void)process; (void)signal_number; (void)info; return 0; }
void pid_namespace_put(struct pid_namespace *ns) { assert(!ns); }
void *kernel_malloc(size_t size)
{ return fail_kernel_allocation ? NULL : malloc(size); }
void kernel_free(void *memory) { free(memory); }

static void finish(struct task *task, uint64_t elapsed)
{
    fake_time += elapsed;
    assert(sched_capture_current_user_frame(&task->frame));
    assert(task->state == TASK_READY && task->running_cpu == fake_cpu);
}

/** @brief Create and publish one modeled runnable task through the slot table. */
static struct task *add_ready_task(uint32_t pid, uint64_t affinity)
{
    struct task *task = alloc_task_slot();
    assert(task);
    task->pid = pid;
    task->kind = TASK_KIND_USER;
    task->running_cpu = SCHED_CPU_NONE;
    task->entry = RELIEFNT_USER_BASE;
    task->stack_top = RELIEFNT_USER_TOP - 4096;
    task->stack_low = task->stack_top - 4096;
    task->as.cr3 = 4096;
    task->frame = (struct trap_frame){.rip = task->entry,
        .rsp = task->stack_top - 16, .cs = RELIEFNT_USER_CS,
        .ss = RELIEFNT_USER_DS, .rflags = 1ULL << 9};
    task->affinity_mask = affinity;
    sched_task_set_state_locked(task, TASK_READY);
    return task;
}

/** @brief Keep one shared MM active without weakening CPU/frame retirement. */
static void check_shared_mm_handoff(void)
{
    struct task *first = add_ready_task(1, 1);
    struct task *peer = add_ready_task(2, 1);
    struct task *separate = add_ready_task(3, 1);
    struct task_address_space_state *shared = calloc(1, sizeof(*shared));
    assert(shared);
    shared->as.cr3 = 0x2000;
    shared->references = 2;
    first->shared_mm = peer->shared_mm = shared;
    separate->as.cr3 = 0x3000;
    peer->state = separate->state = TASK_BLOCKED;

    assert(sched_select_next_user() == first);
    first->state = TASK_BLOCKED;
    assert(sched_capture_current_user_frame(&first->frame));
    sched_task_set_state_locked(peer, TASK_READY);
    uint32_t loads = kernel_cr3_loads;
    assert(sched_select_next_user() == peer);
    assert(kernel_cr3_loads == loads);
    assert(first->running_cpu == SCHED_CPU_NONE && peer->running_cpu == 0);

    peer->state = TASK_BLOCKED;
    assert(sched_capture_current_user_frame(&peer->frame));
    sched_task_set_state_locked(separate, TASK_READY);
    assert(sched_select_next_user() == separate);
    assert(kernel_cr3_loads == loads + 1);
    assert(peer->running_cpu == SCHED_CPU_NONE && separate->running_cpu == 0);

    separate->state = TASK_BLOCKED;
    assert(sched_capture_current_user_frame(&separate->frame));
    assert(!sched_select_next_user());
    assert(kernel_cr3_loads == loads + 2);
    assert(separate->running_cpu == SCHED_CPU_NONE && !current_task[0]);

    for (uint32_t i = 0; i < task_count; ++i) { fair_forget(tasks[i]); free(tasks[i]); }
    free(shared);
    free(tasks);
    sched_init();
}

/** @brief Exercise bitmap growth and the exit of a previously delayed sleeper. */
static void check_candidate_growth_and_sleep(void)
{
    uint32_t first_slot = task_count;
    struct task *first = add_ready_task(100, 2);
    while (task_count < SCHED_TASK_MAX) {
        struct task *sleeper = alloc_task_slot();
        assert(sleeper);
        sleeper->kind = TASK_KIND_USER;
        sleeper->state = TASK_BLOCKED;
    }
    uint32_t second_slot = task_count;
    struct task *second = add_ready_task(200, 2);
    assert(fair_next_candidate(first_slot) == first_slot);
    assert(fair_next_candidate(first_slot + 1) == second_slot);
    fair_sync(NULL);
    assert(first->fair.queued && second->fair.queued && fair_active_tasks[1] == 2);

    eevdf_account(&first->fair, 5000);
    first->state = TASK_BLOCKED;
    fair_sync(NULL);
    assert(first->fair.queued && first->fair.delayed && fair_active_tasks[1] == 1);
    assert(fair_next_candidate(first_slot) == second_slot);
    sched_task_set_state_locked(first, TASK_EXITED);
    fair_sync(NULL);
    assert(!first->fair.queued && fair_active_tasks[1] == 1);
    assert(fair_next_candidate(first_slot) == second_slot);
}

int main(void)
{
    check_shared_mm_handoff();
    for (unsigned i = 0; i < 3; ++i) add_ready_task(i + 1, 1);
    fail_kernel_allocation = true;
    assert(!alloc_task_slot() && task_count == 3);
    fail_kernel_allocation = false;
    struct sched_task_object *clone_object = calloc(1, sizeof(*clone_object));
    assert(clone_object);
    struct task *clone_task = &clone_object->task;
    *clone_task = *tasks[0];
    task_fair_reset(clone_task);
    assert(clone_task->fair.node == &clone_object->fair_node);
    assert(clone_task->fair.node != tasks[0]->fair.node);
    assert(!clone_task->fair.initialized && !clone_task->fair.queued);
    free(clone_object);
    tasks[1]->priority = 5;
    tasks[2]->affinity_mask = 2;
    offline_ap = true;
    assert(fair_choose_cpu(tasks[2]) == SCHED_CPU_NONE);
    offline_ap = false;
    fake_cpu = 0;
    struct task *a = sched_select_next_user();
    assert(a && a != tasks[2]);
    fake_cpu = 1;
    struct task *b = sched_select_next_user();
    assert(b == tasks[2] && b != a);
    assert(a->running_cpu == 0 && b->running_cpu == 1);
    /* The BSP's scheduler round must not consume the AP's local preemption
     * request, even when the BSP tick runs first. */
    fake_cpu = 0;
    sched_on_tick();
    assert(sched_current_cpu_needs_resched());
    finish(a, 0);
    a = sched_select_next_user();
    assert(a && a->running_cpu == 0);
    assert(!sched_current_cpu_needs_resched());
    sched_yield_current();
    assert(sched_current_cpu_needs_resched());
    fake_cpu = 1;
    assert(!sched_current_cpu_needs_resched());
    fake_cpu = 0;
    finish(a, 0);
    a = sched_select_next_user();
    assert(a && a->running_cpu == 0);
    assert(!sched_current_cpu_needs_resched());
    fake_cpu = 1;
    sched_on_cpu_tick();
    assert(sched_current_cpu_needs_resched());
    fake_cpu = 0;
    assert(!sched_current_cpu_needs_resched());
    fake_cpu = 1;
    finish(b, 0);
    assert(sched_select_next_user() == b);
    assert(!sched_current_cpu_needs_resched());
    finish(b, 100);
    /* A captured frame remains reserved until its owner retires CR3. */
    tasks[2]->affinity_mask = 3;
    fake_cpu = 0;
    assert(b->running_cpu == 1);
    tasks[2]->affinity_mask = 2;
    fake_cpu = 1;
    tasks[2]->state = TASK_BLOCKED;
    fake_cpu = 0;
    sched_mark_ready(b->pid);
    assert(b->state == TASK_READY && b->running_cpu == 1);
    assert(!sched_current_cpu_needs_resched()); /* Only the live frame owner can run b. */
    fake_cpu = 1;
    assert(sched_current_cpu_needs_resched());
    tasks[2]->state = TASK_BLOCKED;
    fake_cpu = 1;
    assert(!sched_select_next_user());
    assert(b->running_cpu == SCHED_CPU_NONE && current_pid[1] == 0);
    sched_task_set_state_locked(tasks[2], TASK_READY);
    fake_cpu = 0;
    finish(a, 100);
    for (unsigned i = 0; i < 10000; ++i) {
        a = sched_select_next_user();
        assert(a && a != tasks[2]);
        finish(a, 1000);
    }
    assert(tasks[0]->fair.runtime > 7300000 && tasks[0]->fair.runtime < 7700000);
    assert(tasks[1]->fair.runtime > 2300000 && tasks[1]->fair.runtime < 2700000);
    /* Blocking all local tasks must not prevent an idle CPU stealing work. */
    tasks[0]->state = tasks[1]->state = TASK_BLOCKED;
    tasks[2]->affinity_mask = 3;
    a = sched_select_next_user();
    assert(a == tasks[2] && a->running_cpu == 0);
    finish(a, 1000);
    assert(sched_set_task_affinity(a->pid, 2) == 0);
    assert(!sched_select_next_user());
    /* Reweighting a dequeued sleeper conserves its stored service credit. */
    struct task *sleeper = tasks[0];
    eevdf_dequeue(&fair_queues[sleeper->fair.cpu], &sleeper->fair);
    sleeper->fair.lag = 1000;
    assert(sched_task_priority(sleeper->pid, 5, 1) == 5);
    assert(!sleeper->fair.queued && sleeper->state == TASK_BLOCKED);
    assert(sleeper->fair.lag == 1000 * 1024 / 335);
    sched_task_set_state_locked(sleeper, TASK_READY);
    fake_cpu = 0;
    assert(sched_select_next_user() == sleeper);
    assert(sleeper->fair.weight == 335);
    finish(sleeper, 1000);
    fake_cpu = 1;
    assert(sched_select_next_user() == a && a->running_cpu == 1);
    finish(a, 1000);
    sched_task_set_state_locked(a, TASK_EXITED);
    assert(!sched_select_next_user());
    a->running_cpu = SCHED_CPU_NONE;
    a->flags = TASK_FLAG_RESOURCES_RELEASED;
    a->parent_pid = 0;
    struct eevdf_node *recycled_node = &((struct sched_task_object *)a)->fair_node;
    assert(alloc_task_slot() == a);
    assert(a->fair.node == recycled_node && !a->fair.initialized && !a->fair.queued);
    assert(fair_next_candidate(2) == task_count);
    check_candidate_growth_and_sleep();
    for (unsigned i = 0; i < task_count; ++i) { fair_forget(tasks[i]); free(tasks[i]); }
    free(tasks);
    assert(!fair_queues[0].root && !fair_queues[0].nr_active &&
           !fair_queues[1].root && !fair_queues[1].nr_active);
    puts("PASS scheduler EEVDF integration: preemption, nice shares, affinity, wake, steal, bitmap growth and delayed exit");
}
