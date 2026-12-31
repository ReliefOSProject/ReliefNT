/* Host-only behavioral fixture. Compile with clang (userland.c uses its
 * constant-array folding extension), ASan/UBSan and --gc-sections. Source
 * overrides allow the same executable contracts to run against pre-fix code. */
#include <reliefnt/console.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/spinlock.h>

/* Observe the scheduler's IRQ-excluding critical sections and the interleave
 * injected immediately after one of them is released. */
#ifndef PRESSURE_WAIT_FIXTURE
static void fixture_spin_lock_irqsave(raw_spinlock_t *lock, unsigned long *flags);
static void fixture_spin_unlock_irqrestore(raw_spinlock_t *lock, unsigned long flags);
#undef raw_spin_lock_irqsave
#define raw_spin_lock_irqsave(lock, flags) fixture_spin_lock_irqsave((lock), &(flags))
#define raw_spin_unlock_irqrestore(lock, flags) fixture_spin_unlock_irqrestore((lock), (flags))
#endif

#ifndef TASK_EXIT_SCHED_SOURCE
#define TASK_EXIT_SCHED_SOURCE "modules/scheduler.h"
#endif
#ifndef TASK_EXIT_USERLAND_SOURCE
#define TASK_EXIT_USERLAND_SOURCE "../../kernel/exec/userland.c"
#endif
#include TASK_EXIT_SCHED_SOURCE
#include TASK_EXIT_USERLAND_SOURCE

static unsigned scheduler_lock_depth;
static unsigned execution_lock_depth;
static unsigned file_releases;
static unsigned io_drains;
static unsigned failures;
static bool interrupts_enabled = true;
static unsigned console_calls_with_irqs_disabled;
static void (*after_scheduler_unlock)(void);
static unsigned console_calls;
static unsigned console_calls_while_locked;
static char console_log_buffer[4096];
static size_t console_log_len;

static uint32_t fixture_current_cpu;
static uint32_t fixture_online_cpus = 1;
struct uts_namespace init_uts_ns = { .ns = { .count = REFCOUNT_INIT(2) } };
uint64_t fixture_uptime_us;
uint32_t smp_current_cpu(void) { return fixture_current_cpu; }
uint32_t smp_cpu_count(void) { return fixture_online_cpus; }
bool smp_cpu_online(uint32_t cpu) { return cpu < fixture_online_cpus; }
uint64_t paging_kernel_cr3(void) { return 0x1000; }
void paging_load_cr3(uint64_t cr3) { assert(cr3 == 0x1000); }
uint64_t time_uptime_us(void)
{
#ifdef RELIEFNT_FIXTURE_REAL_GROUPS
    return fixture_uptime_us + scheduler_ticks * (1000000 / RELIEFNT_TICK_HZ);
#else
    return fixture_uptime_us;
#endif
}
uint64_t time_uptime_ms(void) { return 0; }

#ifndef PRESSURE_WAIT_FIXTURE
#ifdef RELIEFNT_FIXTURE_REAL_GROUPS
extern raw_spinlock_t cgroup_account_lock;
static bool account_locked;
#endif

static void fixture_spin_lock_irqsave(raw_spinlock_t *lock, unsigned long *flags)
{
#ifdef RELIEFNT_FIXTURE_REAL_GROUPS
    assert(!account_locked);
    if (lock == &cgroup_account_lock) {
        account_locked = true;
        *flags = interrupts_enabled;
        interrupts_enabled = false;
        return;
    }
#endif
    assert(lock == &scheduler_lock);
    assert(scheduler_lock_depth == 0);
    scheduler_lock_depth = 1;
    *flags = interrupts_enabled;
    interrupts_enabled = false;
}

static void fixture_spin_unlock_irqrestore(raw_spinlock_t *lock, unsigned long flags)
{
#ifdef RELIEFNT_FIXTURE_REAL_GROUPS
    if (lock == &cgroup_account_lock) {
        assert(account_locked);
        account_locked = false;
        interrupts_enabled = flags != 0;
        return;
    }
    assert(!account_locked);
#endif
    assert(lock == &scheduler_lock);
    assert(scheduler_lock_depth == 1);
    scheduler_lock_depth = 0;
    interrupts_enabled = flags != 0;
    if (after_scheduler_unlock) {
        void (*callback)(void) = after_scheduler_unlock;
        after_scheduler_unlock = NULL;
        callback();
    }
}
#endif

static void fixture_console_vprintf(const char *format, va_list arguments)
{
    ++console_calls;
    if (scheduler_lock_depth) ++console_calls_while_locked;
    if (!interrupts_enabled) ++console_calls_with_irqs_disabled;
    if (console_log_len < sizeof(console_log_buffer)) {
        int written = vsnprintf(console_log_buffer + console_log_len,
                                sizeof(console_log_buffer) - console_log_len,
                                format, arguments);
        if (written > 0) {
            size_t available = sizeof(console_log_buffer) - console_log_len - 1;
            console_log_len += (size_t)written < available ? (size_t)written : available;
        }
    }
}

void console_printf(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    fixture_console_vprintf(format, arguments);
    va_end(arguments);
}

void console_log(enum console_log_level level, const char *format, ...)
{
    (void)level;
    va_list arguments;
    va_start(arguments, format);
    fixture_console_vprintf(format, arguments);
    va_end(arguments);
}

#ifndef PRESSURE_REAL_SIGNAL
int kernel_signal_fatal_pending(const struct task_struct *task) { (void)task; return 0; }
#endif
#ifdef PRESSURE_REAL_SIGNAL
static bool fixture_forbid_malloc;
#endif
void *kernel_malloc(size_t size)
{
#ifdef PRESSURE_REAL_SIGNAL
    assert(!fixture_forbid_malloc);
#endif
    return calloc(1, size);
}
void kernel_free(void *ptr) { free(ptr); }
/* This fixture constructs only zero-initialized VMAs.  If it ever exercises
 * a device mapping, fail instead of pretending that retirement succeeded. */
void device_mapping_retire_begin(struct device_mapping *mapping)
{ (void)mapping; abort(); }
void device_mapping_release_range(struct device_mapping *mapping, uint64_t offset,
                                  uint64_t length, bool final_put)
{ (void)mapping; (void)offset; (void)length; (void)final_put; abort(); }
void device_mapping_retire_end(struct device_mapping *mapping)
{ (void)mapping; abort(); }
/* The real SysV release returns immediately for an unattached VMA.  This
 * fixture exercises precisely that case; refuse an attached VMA rather than
 * modeling segment ownership.  File and device puts are unreachable here. */
void sysv_shm_vma_release(struct task_struct *task, struct task_vma *vma)
{ (void)task; if (vma && vma->sysv_shm_attachment) abort(); }
void device_mapping_put(struct device_mapping *mapping)
{ (void)mapping; abort(); }
void task_file_put(struct task_file *description)
{ (void)description; abort(); }
int storage_inode_put(struct storage_inode_ref *reference) { (void)reference; return 0; }
#ifndef RELIEFNT_FIXTURE_REAL_GROUPS
void task_groups_release(struct task_struct *task) { (void)task; }
#endif
__attribute__((noreturn)) void bugcheck_panic(const char *message)
{
    (void)message;
    abort();
}
void kernel_execution_lock_irqsave(uint64_t *flags)
{
    assert(!scheduler_lock_depth);
    ++execution_lock_depth;
    *flags = interrupts_enabled;
    interrupts_enabled = false;
}
void kernel_execution_unlock_irqrestore(uint64_t flags)
{
    assert(execution_lock_depth >= 1);
    --execution_lock_depth;
    interrupts_enabled = flags != 0;
}
void storage_drain_task_io(uint32_t pid)
{ (void)pid; assert(!scheduler_lock_depth); ++io_drains; }
void storage_pause_task_io(uint32_t pid)
{ (void)pid; assert(!scheduler_lock_depth); }
void syscall_record_lock_cancel(struct task_struct *task) { (void)task; }
#ifndef PRESSURE_WAIT_FIXTURE
void kernel_wait_queue_remove(struct kernel_wait_queue *queue, struct task_struct *task)
{ (void)queue; (void)task; }
#endif
#ifndef TASK_EXIT_REAL_POLL_QUEUE
/* The lifecycle fixtures have no poll waiters, but notification must still
 * happen outside scheduler_lock because the production queue wakes tasks. */
void kernel_poll_readiness_notify(void) { assert(!scheduler_lock_depth); }
#endif
uint64_t task_socket_cancel_receive(struct task_struct *task) { (void)task; return 0; }
#ifndef TASK8_WAIT_FRAME_TEST
void task_release_syscall_file(struct task_struct *task) { (void)task; }
#endif
void task_sysv_sem_exit(struct task_struct *task) { (void)task; }
void futex_exit_release(struct task_struct *task) { assert(task); }
void tty_exit_session(struct task_struct *task) { assert(!task->signal || !task->signal->tty); }
void tty_kref_put(struct tty_struct *tty) { assert(!tty); }
void device_vma_close(struct task_vma *vma) { assert(!vma->device_mapping); }
#ifndef RELIEFNT_FIXTURE_REAL_GROUPS
void exit_task_namespaces(struct task_struct *task) { assert(!task->nsproxy); }
void put_mnt_ns(struct mnt_namespace *ns) { assert(!ns); }
#endif
void syscall_release_task_files(struct task_struct *task)
{
    assert(!scheduler_lock_depth);
#ifdef RELIEFNT_FIXTURE_REAL_GROUPS
    put_files_struct(task->files);
    task->files = NULL;
#else
    (void)task;
#endif
    ++file_releases;
}
#ifdef PRESSURE_DESTROY_HOOK
/** @brief Observe modeled address-space destruction at real last-holder cleanup.
 * @param as Borrowed MM immediately before the modeled destruction returns.
 */
void pressure_destroy_hook(struct mm_struct *as);
#endif
/** @brief Model destruction, optionally observing the last-holder boundary.
 * @param as Borrowed MM destroyed by the real scheduler cleanup path.
 */
void address_space_destroy(struct mm_struct *as)
{
#ifdef PRESSURE_DESTROY_HOOK
    pressure_destroy_hook(as);
#else
    (void)as;
#endif
}

void pty_process_exit(uint32_t pid) { (void)pid; }
#ifndef PRESSURE_REAL_SIGNAL
void kernel_signal_flush(struct task_struct *task, bool process, uint64_t mask)
{
    uint64_t *pending = process ? sched_task_process_pending(task) : &task->pending_signals;
    *pending &= ~mask;
}
void kernel_signal_timer_release(struct kernel_sigqueue_entry *entry, bool discard)
{ (void)discard; assert(!entry); }
int kernel_signal_enqueue(struct task_struct *task, bool process, int sig,
                          const struct linux_siginfo *info)
{
    (void)info;
    uint64_t *pending = process ? sched_task_process_pending(task) : &task->pending_signals;
    *pending |= UINT64_C(1) << (sig - 1);
    return 0;
}
#endif
int kernel_signal_queue_task(struct task_struct *task, int signal_number)
{ (void)task; (void)signal_number; return 0; }
int kernel_signal_queue_task_info(struct task_struct *task, int sig,
                                  const struct linux_siginfo *info)
{ (void)task; (void)sig; (void)info; return 0; }
#ifndef PRESSURE_REAL_SIGNAL
bool kernel_signal_default_ignored(int sig) { (void)sig; return false; }
#endif
void task_sysv_sem_stop(struct task_struct *task) { (void)task; }

static void reset_console_log(void)
{
    console_calls = 0;
    console_calls_while_locked = 0;
    console_calls_with_irqs_disabled = 0;
    console_log_len = 0;
    console_log_buffer[0] = 0;
}

static struct task_struct *fixture_task(uint32_t pid, const char *name)
{
    struct task_struct *task = calloc(1, sizeof(struct sched_task_object));
    assert(task);
    task->pid = pid;
    task->tgid = pid;
    task->parent_pid = 0;
    task->process_group = pid;
    task->process_session = pid;
    task->kind = TASK_KIND_USER;
    task->state = TASK_READY;
    task->running_cpu = SCHED_CPU_NONE;
    task_copy_name(task, name);
    task->parent_exit_signal = 17;
    task->flags = TASK_FLAG_WAITABLE_CHILD;
    return task;
}

static void install_tasks(struct task_struct **table, uint32_t count)
{
    tasks = table;
    task_count = count;
    task_capacity = count;
    current_pid[0] = 0;
}

static void check(bool condition, const char *description)
{
    if (!condition) {
        fprintf(stderr, "FAIL %s\n", description);
        ++failures;
    }
}

static void check_log(const char *description, unsigned expected_calls)
{
    printf("%s calls=%u held=%u irq_disabled=%u\n", description, console_calls,
           console_calls_while_locked, console_calls_with_irqs_disabled);
    check(console_calls == expected_calls, description);
    check(console_calls_while_locked == 0, "console must run after scheduler unlock");
    check(console_calls_with_irqs_disabled == 0, "restore saved enabled IRQ state before console");
    assert(interrupts_enabled);
    assert(!scheduler_lock_depth && !execution_lock_depth);
}

static void check_one_exit_log(uint32_t pid, uint64_t code, const char *name)
{
    char expected[160];
    snprintf(expected, sizeof(expected),
             "scheduler task exited pid=%u name=%s code=%llu",
             pid, name, (unsigned long long)code);
    check(strstr(console_log_buffer, expected) != NULL, "exit snapshot pid/name/code");
}

static struct task_struct *snapshot_task;
static void mutate_after_unlock(void)
{
    snapshot_task->pid = 141;
    snapshot_task->exit_code = 99;
    task_copy_name(snapshot_task, "changed-after-unlock");
}

static void repeat_after_unlock(void)
{
    sched_exit(snapshot_task->pid, 24);
}

/* Wait CPU usage must survive reuse of nonleader slots before the parent
 * consumes the group leader. Exercise the real allocator and pidfd wait path. */
static void check_retired_thread_usage(void)
{
    struct task_struct *parent = fixture_task(60, "usage-parent");
    struct task_struct *leader = fixture_task(61, "usage-leader");
    struct task_struct *first = fixture_task(62, "usage-thread-1");
    struct task_struct *second = fixture_task(63, "usage-thread-2");
    struct task_struct *table[] = {parent, leader, first, second};
    install_tasks(table, 4);
    current_task[0] = NULL;
    leader->parent_pid = parent->pid;
    leader->state = first->state = second->state = TASK_EXITED;
    leader->flags |= TASK_FLAG_RESOURCES_RELEASED;
    first->flags = second->flags = TASK_FLAG_RESOURCES_RELEASED;
    first->tgid = second->tgid = leader->pid;
    leader->cpu_user_ticks = RELIEFNT_TICK_HZ;
    leader->cpu_system_ticks = 2 * RELIEFNT_TICK_HZ;
    first->cpu_user_ticks = 3 * RELIEFNT_TICK_HZ;
    first->cpu_system_ticks = 4 * RELIEFNT_TICK_HZ;
    second->cpu_user_ticks = 5 * RELIEFNT_TICK_HZ;
    second->cpu_system_ticks = 6 * RELIEFNT_TICK_HZ;
    struct pid *identity;
    uint64_t ino;
    sched_task_identity_bind(leader, sched_task_identity_prepare());
    identity = leader->identity_token;
    assert(sched_task_pidfd_get(identity, &ino) == 0);
    struct linux_rusage before, after;
    assert(sched_wait_identity(parent->pid, identity, LINUX_WEXITED | LINUX_WNOWAIT,
                               NULL, &before) == leader->pid);
    check(before.ru_utime.tv_sec == 9 && before.ru_utime.tv_usec == 0 &&
          before.ru_stime.tv_sec == 12 && before.ru_stime.tv_usec == 0,
          "wait usage initially includes every thread");

    for (unsigned i = 0; i < 2; ++i) {
        uint64_t flags;
        raw_spin_lock_irqsave(&scheduler_lock, flags);
        struct task_struct *recycled = alloc_task_slot();
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        assert(recycled == (i == 0 ? first : second));
        recycled->pid = recycled->tgid = 70 + i;
        recycled->state = TASK_READY;
        recycled->running_cpu = SCHED_CPU_NONE;
        assert(sched_wait_identity(parent->pid, identity, LINUX_WEXITED | LINUX_WNOWAIT,
                                   NULL, &after) == leader->pid);
        check(memcmp(&before, &after, sizeof(before)) == 0,
              "wait usage survives retired thread slot reuse");
    }
    uint64_t user, system;
    sched_task_cpu_times(leader, true, &user, &system);
    check(user == 9 * RELIEFNT_TICK_HZ && system == 12 * RELIEFNT_TICK_HZ,
          "process clock retains retired thread usage");
    sched_task_cpu_times(leader, false, &user, &system);
    check(user == RELIEFNT_TICK_HZ && system == 2 * RELIEFNT_TICK_HZ,
          "thread clock excludes retired sibling usage");
    assert(sched_wait_identity(parent->pid, identity, LINUX_WEXITED,
                               NULL, &after) == 61);
    check(memcmp(&before, &after, sizeof(before)) == 0,
          "consuming wait reports each retired thread exactly once");
    sched_task_pidfd_put(identity);
    free(parent);
    free(leader);
    free(first);
    free(second);
    tasks = NULL;
    task_count = task_capacity = 0;
}

int main(void)
{
    struct task_struct *exiting = fixture_task(40, "fixture-exit");
    struct task_struct *exit_table[] = {exiting};
    install_tasks(exit_table, 1);
    current_pid[0] = exiting->pid;

    reset_console_log();
    userland_process_exit(23);
    assert(exiting->state == TASK_EXITED);
    check_log("userland first exit", 1);
    check_one_exit_log(40, 23, "fixture-exit");
    assert(exiting->exit_code == 23 && exiting->running_cpu == SCHED_CPU_NONE);
    assert(exiting->flags & TASK_FLAG_RESOURCES_RELEASED);
    assert(file_releases == 1 && io_drains == 1);

    reset_console_log();
    userland_process_exit(24);
    sched_exit(40, 25);
    check_log("userland and scheduler repeated exit", 0);
    /* Logging idempotency must not change the existing status-update contract. */
    assert(exiting->exit_code == 25 && file_releases == 1 && io_drains == 1);

    reset_console_log();
    sched_exit(404, 0);
    check_log("unknown pid", 0);

    struct task_struct *remote = fixture_task(41, "remote-exit");
    struct task_struct *remote_table[] = {remote};
    install_tasks(remote_table, 1);
    remote->running_cpu = 1;
    snapshot_task = remote;
    after_scheduler_unlock = mutate_after_unlock;
    reset_console_log();
    sched_exit(41, UINT64_MAX);
    check_log("scheduler remote exit snapshot", 1);
    check_one_exit_log(41, UINT64_MAX, "remote-exit");
    assert(remote->state == TASK_EXITED && remote->running_cpu == 1);
    assert(!(remote->flags & TASK_FLAG_RESOURCES_RELEASED));
    assert(file_releases == 1 && io_drains == 1);

    /* An already-exited remote task must still clean up after CPU retirement. */
    remote->running_cpu = SCHED_CPU_NONE;
    reset_console_log();
    sched_exit(remote->pid, 26);
    check_log("remote repeated exit after retirement", 0);
    assert(remote->flags & TASK_FLAG_RESOURCES_RELEASED);
    assert(remote->exit_code == 26 && file_releases == 2 && io_drains == 2);

    struct task_struct *nested = fixture_task(42, "nested-exit");
    struct task_struct *nested_table[] = {nested};
    install_tasks(nested_table, 1);
    snapshot_task = nested;
    after_scheduler_unlock = repeat_after_unlock;
    reset_console_log();
    sched_exit(42, 23);
    check_log("exit repeated at unlock boundary", 1);
    check_one_exit_log(42, 23, "nested-exit");
    assert(nested->exit_code == 24 && file_releases == 3 && io_drains == 3);

    struct task_struct *bounded = fixture_task(43, "bounded-exit");
    struct task_struct *bounded_table[] = {bounded};
    char long_name[128];
    memset(long_name, 'x', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = 0;
    bounded->name = long_name;
    install_tasks(bounded_table, 1);
    reset_console_log();
    sched_exit(43, 27);
    check_log("bounded exit name", 1);
    char truncated[SCHED_TASK_NAME_LEN];
    memset(truncated, 'x', sizeof(truncated) - 1);
    truncated[sizeof(truncated) - 1] = 0;
    char expected[160];
    snprintf(expected, sizeof(expected),
             "[reliefnt] scheduler task exited pid=43 name=%s code=27\n", truncated);
    check(strcmp(console_log_buffer, expected) == 0, "bounded NUL-terminated exit name");

    struct task_struct *waiter = fixture_task(50, "fixture-waiter");
    struct task_struct *child = fixture_task(51, "fixture-child");
    child->parent_pid = waiter->pid;
    child->parent_exit_signal = 17;
    child->state = TASK_EXITED;
    child->exit_code = 7;
    struct task_struct *wait_table[] = {waiter, child};
    install_tasks(wait_table, 2);

    const uint32_t child_pid = child->pid;
    unsigned releases_before_wait = file_releases;
    int status = -1;
    struct linux_siginfo info;
    reset_console_log();
    assert(sched_wait_reap(waiter->pid, child_pid, 4 | 0x01000000u, &status, &info)
           == child_pid);
    check_log("WNOWAIT", 0);
    assert(child->pid == child_pid && status == (7 << 8));
    assert(info.fields.child.pid == (int32_t)child_pid && info.fields.child.status == 7);
    assert(file_releases == releases_before_wait);

    reset_console_log();
    int64_t reap_result = sched_wait_reap(waiter->pid, child_pid, 4, &status, &info);
    assert(reap_result == child_pid && child->pid == 0);
    assert(status == (7 << 8));
    assert(info.fields.child.pid == (int32_t)child_pid && info.fields.child.status == 7);
    check_log("wait reaped", 1);
    check(strstr(console_log_buffer, "scheduler wait reaped pid=51 by pid=50") != NULL,
          "reap log retains consumed pid");
    assert(file_releases == releases_before_wait + 1);

    reset_console_log();
    status = -1;
    assert(sched_wait_reap(waiter->pid, child_pid, 4, &status, NULL) == 0);
    assert(status == -1);
    check_log("already reaped", 0);
    assert(sched_wait_reap(999, -1, 4, NULL, NULL) == -2);

    child->pid = child_pid;
    child->parent_pid = waiter->pid;
    child->parent_exit_signal = 17;
    child->state = TASK_READY;
    reset_console_log();
    assert(sched_wait_reap(waiter->pid, child_pid, 4, NULL, NULL) == -RELIEFOS_EAGAIN);
    child->state = TASK_STOPPED;
    child->child_event = TASK_CHILD_EVENT_STOPPED;
    child->stop_signal = 19;
    assert(sched_wait_reap(waiter->pid, child_pid, 2, &status, NULL) == child_pid);
    assert(status == ((19 << 8) | 0x7f) && child->child_event == TASK_CHILD_EVENT_NONE);
    child->state = TASK_READY;
    child->child_event = TASK_CHILD_EVENT_CONTINUED;
    assert(sched_wait_reap(waiter->pid, child_pid, 8, &status, NULL) == child_pid);
    assert(status == 0xffff && child->child_event == TASK_CHILD_EVENT_NONE);
    check_log("live/stopped/continued waits", 0);

    /* Unlock must restore rather than unconditionally enable an IRQ-disabled
     * caller. The contract excludes scheduler-lock-induced console latency,
     * not interrupt suppression that the caller already owned. */
    struct task_struct *irq_disabled = fixture_task(52, "irq-disabled-caller");
    struct task_struct *irq_table[] = {irq_disabled};
    install_tasks(irq_table, 1);
    reset_console_log();
    interrupts_enabled = false;
    sched_exit(52, 0);
    check(console_calls == 1 && !console_calls_while_locked &&
          console_calls_with_irqs_disabled == 1, "IRQ-disabled caller console after unlock");
    assert(!interrupts_enabled && !scheduler_lock_depth && !execution_lock_depth);
    interrupts_enabled = true;
    printf("IRQ-disabled caller preserved: calls=%u held=%u irq_disabled=%u\n",
           console_calls, console_calls_while_locked, console_calls_with_irqs_disabled);

    check_retired_thread_usage();

    free(exiting);
    free(remote);
    free(nested);
    free(bounded);
    free(waiter);
    free(child);
    free(irq_disabled);
    tasks = NULL;
    task_count = 0;

    printf("task-exit logging failures=%u\n", failures);
    return failures ? 1 : 0;
}

#include "exec_source_fixture_stubs.h"
/* This exit-log fixture has no executable inode denial to retire. */
void storage_inode_allow_write(struct storage_inode_ref *inode){assert(!inode);}
