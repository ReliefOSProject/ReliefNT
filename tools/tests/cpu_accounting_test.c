#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "modules/scheduler.h"
#include "sysv_shm_fixture_stubs.h"

static uint32_t fixture_cpu;
static uint32_t fixture_cpu_count = 2;
static uint64_t fixture_online_mask = 3;
static uint64_t fixture_us;

uint32_t smp_current_cpu(void) { return fixture_cpu; }
uint32_t smp_cpu_count(void) { return fixture_cpu_count; }
bool smp_cpu_online(uint32_t cpu)
{ return cpu < fixture_cpu_count && (fixture_online_mask & (1ULL << cpu)); }
uint64_t time_uptime_us(void) { return fixture_us; }
uint64_t time_ticks(void) { return fixture_us / 10000; }
int time_clock_get(int32_t clock, struct linux_timespec *value)
{ (void)clock; (void)value; abort(); }
bool kernel_signal_default_ignored(int signal_number)
{ (void)signal_number; abort(); }
void kernel_signal_timer_queue(struct task *task, bool process,
                                struct kernel_sigqueue_entry *entry, uint64_t expirations)
{ (void)task; (void)process; (void)entry; (void)expirations; abort(); }
uint64_t paging_kernel_cr3(void) { return 0x1000; }
void paging_load_cr3(uint64_t cr3) { assert(cr3 == 0x1000); }
void kernel_spin_init(struct kernel_spinlock *lock) { lock->state = 0; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ assert(!lock->state); lock->state = 1; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)flags; assert(lock->state); lock->state = 0; }
void *kernel_malloc(size_t size) { return malloc(size); }
void kernel_free(void *memory) { free(memory); }
int kernel_signal_fatal_pending(const struct task *task)
{ (void)task; return 0; }
int kernel_signal_enqueue(struct task *task, bool process, int signal_number,
                          const struct linux_siginfo *info)
{ (void)task; (void)process; (void)signal_number; (void)info; abort(); }
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }

static struct task *start_task(uint32_t cpu, uint32_t pid)
{
    struct task *task = alloc_task_slot();
    assert(task);
    task->pid = pid;
    task->kind = TASK_KIND_USER;
    task->state = TASK_READY;
    task->running_cpu = SCHED_CPU_NONE;
    task->entry = RELIEFNT_USER_BASE + 0x1000;
    task->stack_top = RELIEFNT_USER_TOP - 4096;
    task->stack_low = task->stack_top - 4096;
    task->affinity_mask = 1ULL << cpu;
    sched_task_as(task)->cr3 = 0x2000;
    task->frame = (struct trap_frame){
        .rip = task->entry, .rsp = task->stack_low + 128,
        .cs = RELIEFNT_USER_CS, .ss = RELIEFNT_USER_DS,
        .rflags = 1ULL << 9,
    };
    fixture_cpu = cpu;
    assert(sched_select_next_user() == task);
    assert(task->state == TASK_RUNNING && task->running_cpu == cpu);
    return task;
}

static void discard_fixture(void)
{
    for (uint32_t i = 0; i < task_count; ++i) free(tasks[i]);
    free(tasks);
    tasks = NULL;
    task_count = task_capacity = 0;
}

/* A 4 Hz AP and a 100 Hz BSP must report the same duration for one busy second.
 * This mirrors the measured VMware timer mismatch without real hardware. */
static void test_time_does_not_depend_on_interrupt_count(unsigned ap_every)
{
    fixture_cpu = 0;
    fixture_us = 0;
    fixture_online_mask = 3;
    sched_init();
    struct task *bsp = start_task(0, 41);
    struct task *ap = start_task(1, 42);
    uint64_t busy_before[2], idle_before[2], busy_after[2], idle_after[2];
    sched_cpu_runtime_snapshot(busy_before, idle_before, NULL, NULL, 2);
    for (unsigned tick = 1; tick <= 100; ++tick) {
        fixture_us = tick * 10000ULL;
        fixture_cpu = 0;
        sched_on_tick();
        if (tick % ap_every == 0) {
            fixture_cpu = 1;
            sched_on_cpu_tick();
        }
    }
    sched_cpu_runtime_snapshot(busy_after, idle_after, NULL, NULL, 2);
    assert(busy_after[0] - busy_before[0] == 100);
    assert(busy_after[1] - busy_before[1] == 100);
    assert(idle_after[0] == idle_before[0] && idle_after[1] == idle_before[1]);
    assert(bsp->cpu_ticks == 100 && ap->cpu_ticks == 100);
    unsigned char fair_before[sizeof(ap->fair)];
    memcpy(fair_before, &ap->fair, sizeof(fair_before));

    /* Repeated IRQs and reads at the same instant cannot manufacture time. */
    for (unsigned i = 0; i < 100; ++i) sched_on_cpu_tick();
    sched_cpu_runtime_snapshot(busy_after, idle_after, NULL, NULL, 2);
    assert(busy_after[0] - busy_before[0] == 100);
    assert(busy_after[1] - busy_before[1] == 100);
    assert(bsp->cpu_ticks == 100 && ap->cpu_ticks == 100);
    assert(!memcmp(fair_before, &ap->fair, sizeof(fair_before)));
    uint64_t busy_total, idle_total;
    sched_cpu_ticks(&busy_total, &idle_total);
    assert(busy_total == busy_after[0] + busy_after[1]);
    assert(idle_total == idle_after[0] + idle_after[1]);
    assert(sched_task_cpu_ticks(ap, false) == 100);
    ap->tgid = bsp->pid;
    assert(sched_task_cpu_ticks(ap, true) == 200);
    discard_fixture();
}

static void advance_ticks(unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        fixture_us += 10000;
        fixture_cpu = 0;
        sched_on_tick();
    }
}

static void test_idle_reservation_and_migration(void)
{
    fixture_cpu = 0;
    fixture_us = 0;
    fixture_online_mask = 3;
    sched_init();
    /* A RUNNING pid-0 task is still idle; state alone is not ownership. */
    struct task *idle = alloc_task_slot();
    idle->state = TASK_RUNNING;
    idle->kind = TASK_KIND_KERNEL;
    idle->running_cpu = 0;
    struct task *task = start_task(0, 51);
    advance_ticks(10);
    fixture_cpu = 0;
    sched_block_current();
    advance_ticks(5);
    assert(task->state == TASK_BLOCKED && task->running_cpu == 0);
    assert(sched_task_cpu_ticks(task, false) == 15);
    fixture_cpu = 0;
    assert(sched_select_next_user() == NULL);
    task->affinity_mask = 2;
    sched_wake_interruptible(task);
    fixture_cpu = 1;
    assert(sched_select_next_user() == task);
    advance_ticks(10);
    uint64_t busy[2], idle_ticks[2];
    sched_cpu_runtime_snapshot(busy, idle_ticks, NULL, NULL, 2);
    assert(busy[0] == 15 && idle_ticks[0] == 10);
    assert(busy[1] == 10 && idle_ticks[1] == 15);
    assert(task->cpu_ticks == 25);
    /* EXITED but reserved remains an owner until the CPU retires it. */
    task->state = TASK_EXITED;
    advance_ticks(1);
    assert(task->cpu_ticks == 26);
    fixture_cpu = 1;
    assert(sched_select_next_user() == NULL);
    advance_ticks(1);
    assert(task->cpu_ticks == 26);
    discard_fixture();
}

static void test_offline_and_slot_reuse(void)
{
    fixture_cpu = 0;
    fixture_us = 0;
    fixture_online_mask = 1;
    sched_init();
    advance_ticks(20);
    uint64_t busy[2], idle[2];
    sched_cpu_ticks_per_cpu(busy, idle, 2);
    assert(!busy[0] && idle[0] == 20 && !busy[1] && !idle[1]);
    fixture_online_mask = 3;
    struct task *task = start_task(1, 61);
    advance_ticks(10);
    assert(task->cpu_ticks == 10);
    fixture_cpu = 1;
    task->state = TASK_EXITED;
    assert(sched_select_next_user() == NULL);
    task->flags |= TASK_FLAG_RESOURCES_RELEASED;
    struct task *reused = alloc_task_slot();
    assert(reused == task && !reused->cpu_ticks);
    sched_cpu_ticks_per_cpu(busy, idle, 2);
    assert(busy[1] == 10 && !idle[1]);
    /* AP events and clock interpolation alone cannot advance USER_HZ. */
    fixture_us += 999999999;
    sched_on_cpu_tick();
    sched_cpu_ticks_per_cpu(busy, idle, 2);
    assert(busy[1] == 10 && !idle[1]);
    discard_fixture();
}

static void test_user_kernel_modes(void)
{
    fixture_cpu = 0;
    fixture_us = 0;
    fixture_online_mask = 1;
    sched_init();
    struct task *t = start_task(0, 71);
    sched_account_mode(false);
    advance_ticks(20);
    sched_account_mode(true);
    advance_ticks(7);
    sched_account_mode(false);
    advance_ticks(3);
    uint64_t user[2] = {0}, system[2] = {0}, idle[2] = {0}, u, k;
    sched_cpu_times(user, system, idle, 2);
    assert(user[0] == 23 && system[0] == 7 && !idle[0]);
    assert(t->cpu_ticks == 30 && t->cpu_user_ticks == 23 && t->cpu_system_ticks == 7);
    sched_task_cpu_times(t, false, &u, &k);
    assert(u == 23 && k == 7);
    sched_account_mode(true);
    advance_ticks(2);
    assert(sched_try_resume_current_user_frame(&t->frame) == false); /* tick requires scheduling */
    assert(sched_capture_current_user_frame(&t->frame));
    assert(sched_select_next_user() == t);
    sched_account_mode(false);
    sched_task_cpu_times(t, true, &u, &k);
    assert(u == 23 && k == 9);
    discard_fixture();
}

static int32_t encoded_cpu_clock(uint32_t pid, bool thread, unsigned kind)
{
    return (int32_t)((~pid << 3) | (thread ? 4U : 0U) | kind);
}

/** @brief Read real thread/group CPU time, including retired worker time. */
static void test_cpu_clocks(void)
{
    fixture_cpu = 0;
    fixture_us = 0;
    fixture_online_mask = 3;
    sched_init();
    struct task *leader = start_task(0, 81);
    struct task *worker = start_task(1, 82);
    worker->tgid = leader->pid;
    fixture_cpu = 0;
    sched_account_mode(false);
    fixture_cpu = 1;
    sched_account_mode(true);
    advance_ticks(125);
    struct linux_timespec value;
    assert(sched_cpu_clock_get(LINUX_CLOCK_THREAD_CPUTIME_ID, false, &value) == 0);
    assert(value.tv_sec == 1 && value.tv_nsec == 250000000);
    assert(sched_cpu_clock_get(LINUX_CLOCK_PROCESS_CPUTIME_ID, false, &value) == 0);
    assert(value.tv_sec == 2 && value.tv_nsec == 500000000);
    /* glibc uses negative Linux CPU-clock IDs, including PID-zero forms. */
    assert(sched_cpu_clock_get(encoded_cpu_clock(0, true, 2), false, &value) == 0);
    assert(value.tv_sec == 1 && value.tv_nsec == 250000000);
    assert(sched_cpu_clock_get(encoded_cpu_clock(leader->pid, true, 0), false, &value) == 0);
    assert(value.tv_sec == 1 && value.tv_nsec == 250000000);
    assert(sched_cpu_clock_get(encoded_cpu_clock(leader->pid, true, 1), false, &value) == 0);
    assert(value.tv_sec == 1 && value.tv_nsec == 250000000);
    assert(sched_cpu_clock_get(encoded_cpu_clock(worker->pid, true, 1), false, &value) == 0);
    assert(value.tv_sec == 0 && value.tv_nsec == 0);
    assert(sched_cpu_clock_get(encoded_cpu_clock(leader->pid, false, 2), false, &value) == 0);
    assert(value.tv_sec == 2 && value.tv_nsec == 500000000);
    assert(sched_cpu_clock_get(encoded_cpu_clock(0, false, 1), false, &value) == 0);
    assert(value.tv_sec == 1 && value.tv_nsec == 250000000);
    /* Linux permits gettime for the caller's own nonleader process-clock ID. */
    fixture_cpu = 1;
    assert(sched_cpu_clock_get(encoded_cpu_clock(worker->pid, false, 2), false, &value) == 0);
    assert(value.tv_sec == 2 && value.tv_nsec == 500000000);
    assert(sched_cpu_clock_get(encoded_cpu_clock(worker->pid, false, 2), true, &value) == -LINUX_EINVAL);
    fixture_cpu = 0;
    assert(sched_cpu_clock_get(encoded_cpu_clock(worker->pid, false, 2), false, &value) == -LINUX_EINVAL);
    struct task *other = alloc_task_slot();
    assert(other);
    other->pid = 83;
    other->kind = TASK_KIND_USER;
    other->state = TASK_BLOCKED;
    other->cpu_user_ticks = 42;
    assert(sched_cpu_clock_get(encoded_cpu_clock(other->pid, true, 2), false, &value) == -LINUX_EINVAL);
    assert(sched_cpu_clock_get(encoded_cpu_clock(other->pid, false, 2), false, &value) == 0);
    assert(value.tv_sec == 0 && value.tv_nsec == 420000000);
    assert(sched_cpu_clock_get(encoded_cpu_clock(999, false, 2), true, NULL) == -LINUX_EINVAL);
    assert(sched_cpu_clock_get(-5, false, &value) == -LINUX_EINVAL);
    assert(sched_cpu_clock_get(INT32_MIN, false, &value) == -LINUX_EINVAL);
    cpu_accounting_retire_thread(worker);
    worker->pid = 0;
    assert(sched_cpu_clock_get(LINUX_CLOCK_PROCESS_CPUTIME_ID, false, &value) == 0);
    assert(value.tv_sec == 2 && value.tv_nsec == 500000000);
    assert(sched_cpu_clock_get(LINUX_CLOCK_THREAD_CPUTIME_ID, true, &value) == 0);
    assert(value.tv_sec == 0 && value.tv_nsec == 10000000);
    assert(sched_cpu_clock_get(LINUX_CLOCK_PROCESS_CPUTIME_ID, true, NULL) == 0);
    value.tv_sec = 7;
    assert(sched_cpu_clock_get(99, false, &value) == -LINUX_EINVAL);
    assert(value.tv_sec == 7);
    discard_fixture();
}

int main(void)
{
    test_time_does_not_depend_on_interrupt_count(25);
    test_time_does_not_depend_on_interrupt_count(1);
    test_idle_reservation_and_migration();
    test_offline_and_slot_reuse();
    test_user_kernel_modes();
    test_cpu_clocks();
    puts("PASS CPU accounting: BSP USER_HZ, AP cadence, idle, reservations, migration, snapshots and reuse");
    return 0;
}
