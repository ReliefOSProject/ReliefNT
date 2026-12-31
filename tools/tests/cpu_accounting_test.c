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
static int rlimit_signals[8];
static unsigned rlimit_signal_count;

/* No process in this fixture creates or changes its inherited UTS identity. */
struct uts_namespace init_uts_ns = { .ns = { .count = REFCOUNT_INIT(2) } };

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
void kernel_signal_timer_queue(struct task_struct *task, bool process,
                                struct kernel_sigqueue_entry *entry, uint64_t expirations)
{ (void)task; (void)process; (void)entry; (void)expirations; abort(); }
uint64_t paging_kernel_cr3(void) { return 0x1000; }
void paging_load_cr3(uint64_t cr3) { assert(cr3 == 0x1000); }
void *kernel_malloc(size_t size) { return malloc(size); }
void kernel_free(void *memory) { free(memory); }
int kernel_signal_fatal_pending(const struct task_struct *task)
{ (void)task; return 0; }
int kernel_signal_enqueue(struct task_struct *task, bool process, int signal_number,
                          const struct linux_siginfo *info)
{
    (void)info;
    assert(task && task->state != TASK_EXITED && process && rlimit_signal_count < 8);
    rlimit_signals[rlimit_signal_count++] = signal_number;
    __atomic_fetch_or(sched_task_process_pending(task),
                      1ULL << (signal_number - 1), __ATOMIC_SEQ_CST);
    return 0;
}
void console_log(enum console_log_level level, const char *format, ...)
{ (void)level; (void)format; }

static struct task_struct *start_task(uint32_t cpu, uint32_t pid)
{
    struct task_struct *task = alloc_task_slot();
    assert(task);
    task->pid = pid;
    task->kind = TASK_KIND_USER;
    sched_task_set_state_locked(task, TASK_READY);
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
    for (uint32_t i = 0; i < task_count; ++i) {
        if (tasks[i] != &init_task_storage.task) free(tasks[i]);
    }
    free(tasks);
    tasks = NULL;
    fair_candidates = NULL;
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
    struct task_struct *bsp = start_task(0, 41);
    struct task_struct *ap = start_task(1, 42);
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

/** @brief Advance both busy CPUs by one shared USER_HZ interval per step. */
static void advance_parallel_ticks(unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        fixture_us += 10000;
        fixture_cpu = 0;
        sched_on_tick();
        fixture_cpu = 1;
        sched_on_cpu_tick();
    }
}

static void test_process_cpu_limit_and_nice_limit(void)
{
    fixture_cpu = 0;
    fixture_us = 0;
    fixture_online_mask = 3;
    rlimit_signal_count = 0;
    sched_init();
    struct task_struct *leader = start_task(0, 91);
    struct task_struct *worker = start_task(1, 92);
    worker->tgid = leader->pid;
    struct task_rlimit_state *shared = malloc(sizeof(*shared));
    assert(shared);
    *shared = leader->limits;
    shared->references = 2;
    leader->shared_limits = shared;
    worker->shared_limits = shared;
    worker->shared_process_pending = &leader->process_pending_signals;

    struct linux_rlimit64 cpu_limit = {1, 3};
    assert(sched_task_rlimit_set(leader, LINUX_RLIMIT_CPU, &cpu_limit, true, NULL) == 0);
    advance_parallel_ticks(25);
    assert(rlimit_signal_count == 0 && shared->cpu_ticks == 50);
    advance_parallel_ticks(25);
    assert(rlimit_signal_count == 1 && rlimit_signals[0] == LINUX_SIGXCPU);
    assert(shared->cpu_ticks == 100 && shared->cpu.rlim_cur == 2);
    leader->process_pending_signals = 0;
    advance_parallel_ticks(50);
    assert(rlimit_signal_count == 2 && rlimit_signals[1] == LINUX_SIGXCPU);
    assert(shared->cpu_ticks == 200 && shared->cpu.rlim_cur == 3);
    leader->state = TASK_EXITED;
    advance_parallel_ticks(1);
    assert(shared->cpu_ticks == 202);
    leader->running_cpu = SCHED_CPU_NONE;
    current_task[0] = NULL;
    current_pid[0] = 0;
    advance_parallel_ticks(98);
    assert(rlimit_signal_count == 3 && rlimit_signals[2] == LINUX_SIGKILL);
    assert(shared->cpu_ticks == 300);
    assert(leader->process_pending_signals & (1ULL << (LINUX_SIGKILL - 1)));
    advance_parallel_ticks(1);
    assert(rlimit_signal_count == 3);

    struct linux_rlimit64 nice_limit = {5, 10};
    assert(sched_task_rlimit_set(leader, LINUX_RLIMIT_NICE, &nice_limit,
                                 true, NULL) == 0);
    assert(sched_task_priority(worker->pid, 19, 1) == 19);
    int applied_priority;
    assert(sched_task_priority_set(worker->pid, 14, leader, &applied_priority) ==
           -LINUX_EACCES);
    assert(sched_task_priority_set(worker->pid, 15, leader, &applied_priority) == 0 &&
           applied_priority == 15);
    worker->cap_permitted = 1ULL << CAP_KILL;
    assert(sched_task_priority_set(worker->pid, 14, leader, &applied_priority) ==
           -LINUX_EACCES);
    assert(sched_task_priority_set(worker->pid, 19, leader, &applied_priority) ==
           -LINUX_EPERM);
    assert(task_nice(worker) == 15);
    leader->cap_permitted = worker->cap_permitted;
    assert(sched_task_priority_set(worker->pid, 19, leader, &applied_priority) == 0 &&
           applied_priority == 19);
    leader->cap_effective = 1ULL << CAP_SYS_NICE;
    leader->cap_permitted = leader->cap_effective;
    assert(sched_task_priority_set(worker->pid, -20, leader, &applied_priority) == 0 &&
           applied_priority == -20);

    leader->shared_limits = NULL;
    worker->shared_limits = NULL;
    free(shared);
    discard_fixture();
}

static void test_idle_reservation_and_migration(void)
{
    fixture_cpu = 0;
    fixture_us = 0;
    fixture_online_mask = 3;
    sched_init();
    /* A RUNNING pid-0 task is still idle; state alone is not ownership. */
    struct task_struct *idle = alloc_task_slot();
    idle->state = TASK_RUNNING;
    idle->kind = TASK_KIND_KERNEL;
    idle->running_cpu = 0;
    struct task_struct *task = start_task(0, 51);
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
    struct task_struct *task = start_task(1, 61);
    advance_ticks(10);
    assert(task->cpu_ticks == 10);
    fixture_cpu = 1;
    task->state = TASK_EXITED;
    assert(sched_select_next_user() == NULL);
    task->flags |= TASK_FLAG_RESOURCES_RELEASED;
    struct task_struct *reused = alloc_task_slot();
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
    struct task_struct *t = start_task(0, 71);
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
    struct task_struct *leader = start_task(0, 81);
    struct task_struct *worker = start_task(1, 82);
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
    struct task_struct *other = alloc_task_slot();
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
    test_process_cpu_limit_and_nice_limit();
    puts("PASS CPU accounting: USER_HZ, process CPU/nice limits, AP cadence, idle, migration and reuse");
    return 0;
}
