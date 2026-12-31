/* SPDX-License-Identifier: Apache-2.0 */
/** @file @brief Exercise prctl and orphan adoption through the real scheduler. */
#define main exit_logging_fixture_main
#include "task_exit_logging_test.c"
#undef main
#include <linux/futex.h>
#include "../../kernel/syscall/process/process.c"

/* Linux x86-64 ABI numbers, independent of the kernel's dispatch table. */
enum { SUBREAPER_SET = 36, SUBREAPER_GET = 37, CHILD_SIGNAL = 17 };

/** @brief Check the fixture's user-buffer boundary.
 * @param address Host operand. @param length Byte count.
 * @return True for ranges admitted by the fixture.
 */
bool user_range_ok(uint64_t address, uint64_t length)
{
    return address >= 4096 && length <= UINT64_MAX - address;
}

/** @brief Check a writable user operand.
 * @param address Host operand. @param length Byte count.
 * @return True for ranges admitted by the fixture.
 */
bool user_range_writable(uint64_t address, uint64_t length)
{
    return user_range_ok(address, length);
}

/** @brief No file tables are shared in the synthetic thread group.
 * @param task The caller replacing its image. @return Zero for its empty table.
 */
int syscall_unshare_task_files(struct task_struct *task)
{
    assert(task == sched_current_task() && !task->files);
    return 0;
}

/** @brief There is no shared signal queue to detach in the synthetic group.
 * @param task The exec caller, with scheduler lock held.
 */
void kernel_signal_detach_process(struct task_struct *task)
{
    assert(scheduler_lock_depth && task == sched_current_task() && !task->shared_process_signal_queue);
}

/** @brief Check that the synthetic exec caller has no futex registrations.
 * @param task The caller replacing its image.
 */
void futex_exec_release(struct task_struct *task)
{
    assert(task == sched_current_task() && !task->robust_list && !task->clear_child_tid);
    task->futex_state = FUTEX_STATE_OK;
}

/** @brief Select the simulated current task on the fixture's CPU. @param task New caller. */
static void select_caller(struct task_struct *task)
{
    current_pid[0] = task->pid;
    current_task[0] = task;
}

/** @brief Link a synthetic process to its creating thread.
 * @param child Borrowed child. @param creator Borrowed parent thread.
 */
static void link_child(struct task_struct *child, const struct task_struct *creator)
{
    child->parent_pid = sched_task_tgid(creator);
    child->pdeath_parent_pid = creator->pid;
}

/** @brief Check prctl, subsequent orphan ownership, SIGCHLD and wait. @return Zero on success. */
int main(void)
{
    struct task_struct *init = fixture_task(1, "init");
    struct task_struct *outer = fixture_task(40, "outer-reaper");
    struct task_struct *near = fixture_task(41, "near-reaper");
    struct task_struct *exec_thread = fixture_task(42, "reaper-exec-thread");
    struct task_struct *parent = fixture_task(43, "dying-parent");
    struct task_struct *child = fixture_task(44, "live-child");
    struct task_struct *zombie = fixture_task(45, "zombie-child");
    struct task_struct *last_thread = fixture_task(46, "last-live-parent-thread");
    struct task_struct *table[] = {init, outer, near, exec_thread, parent, child, zombie, last_thread};
    install_tasks(table, sizeof(table) / sizeof(table[0]));
    link_child(outer, init);
    link_child(near, outer);
    link_child(exec_thread, outer);
    exec_thread->tgid = near->pid;
    exec_thread->flags = 0;
    link_child(parent, exec_thread);
    link_child(last_thread, exec_thread);
    last_thread->tgid = parent->pid;
    last_thread->flags = 0;
    link_child(child, parent);
    link_child(zombie, parent);
    /* The old parent's exit must not itself supply the adopted zombie's SIGCHLD. */
    parent->parent_exit_signal = 0;
    parent->running_cpu = 1; /* Already exited, but awaiting remote CPU quiescence. */

    select_caller(outer);
    struct { int flag; unsigned canary; } value = {-1, 0x12345678};
    assert(!syscall_process_prctl(SUBREAPER_GET, (uintptr_t)&value.flag, 1, 2, 3));
    assert(!value.flag && value.canary == 0x12345678);
    assert(!syscall_process_prctl(SUBREAPER_SET, 1, 0, 0, 0));
    select_caller(exec_thread);
    assert(!syscall_process_prctl(SUBREAPER_SET, UINT64_C(1) << 32, 1, 2, 3));
    select_caller(near);
    assert(!syscall_process_prctl(SUBREAPER_GET, (uintptr_t)&value.flag, 0, 0, 0) &&
           value.flag == 1 && value.canary == 0x12345678);
    assert(syscall_process_prctl(SUBREAPER_GET, 1, 0, 0, 0) == -LINUX_EFAULT);
    select_caller(exec_thread);
    assert(!sched_prepare_exec_current(exec_thread) && exec_thread->pid == 41);
    assert(!syscall_process_prctl(SUBREAPER_GET, (uintptr_t)&value.flag, 0, 0, 0) && value.flag == 1);

    assert(!user_namespace_create(init, &zombie->user_ns));
    struct user_namespace *zombie_scope = get_user_ns(zombie->user_ns);
    sched_exit(zombie->pid, 37);
    assert(zombie->user_ns == zombie_scope && refcount_read(&zombie_scope->ns.count) == 2);
    assert(!*sched_task_process_pending(exec_thread));
    sched_exit(parent->pid, 24);
    assert(child->parent_pid == parent->pid && child->pdeath_parent_pid == last_thread->pid);
    sched_exit(last_thread->pid, 24);
    assert(child->parent_pid == 41 && child->pdeath_parent_pid == 41);
    assert(!sched_wait_reap(outer->pid, 45, LINUX_WEXITED, NULL, NULL));
    assert(*sched_task_process_pending(exec_thread) & (UINT64_C(1) << (CHILD_SIGNAL - 1)));
    int status = 0;
    assert(sched_wait_reap(41, 45, LINUX_WEXITED | LINUX_WNOTHREAD, &status, NULL) == 45 &&
           status == 37 << 8 && !sched_find(45));
    assert(!zombie->user_ns && refcount_read(&zombie_scope->ns.count) == 1);
    put_user_ns(zombie_scope);

    assert(!syscall_process_prctl(SUBREAPER_SET, 0, 0, 0, 0));
    assert(!syscall_process_prctl(SUBREAPER_GET, (uintptr_t)&value.flag, 0, 0, 0) && !value.flag);
    assert(child->parent_pid == 41);
    sched_exit(41, 0);
    assert(child->parent_pid == 40 && child->pdeath_parent_pid == 40);
    sched_exit(40, 0);
    assert(child->parent_pid == 1 && child->pdeath_parent_pid == 1);

    current_task[0] = NULL;
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); ++i) free(table[i]);
    puts("PASS subreaper prctl, thread-group exec, nearest adoption, SIGCHLD and wait");
    return 0;
}
