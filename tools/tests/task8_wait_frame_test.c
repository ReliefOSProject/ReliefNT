/* SPDX-License-Identifier: Apache-2.0 */
/** @file @brief Actual wait dispatch through the real frame/scheduler retry gate. */
#define TASK8_WAIT_FRAME_TEST 1
#include "task8_wait_swap_test.c"

static unsigned release_calls;
static struct task *storage_waiter;
uint32_t graphics_service_process_retirements(uint32_t n) { assert(execution_lock_depth && n==2);return 0; }
void driver_manager_process_audio_faults(void) { assert(execution_lock_depth); }
void usb_process_work(void) { assert(execution_lock_depth); }
void input_process_pending(void) { assert(execution_lock_depth); }
void task_socket_stage_enter(struct task *task,const struct trap_frame *frame) { assert(task && frame); }
void task_transfer_enter(struct task *task,const struct trap_frame *frame) { assert(task && frame); }
void task_vector_enter(struct task *task,const struct trap_frame *frame) { assert(task && frame); }
void task_lookup_scope_begin(struct task *task,const struct trap_frame *frame) { assert(task && frame); }
/* Model a storage completion and the storage queue's one-tick fallback. */
uint64_t storage_wait_begin(void)
{
    assert(execution_lock_depth);
    if (storage_waiter == sched_current_task()) storage_waiter = NULL;
    return 0;
}
void storage_wait_sleep(uint64_t generation)
{
    assert(execution_lock_depth && !generation);
    storage_waiter = sched_current_task();
    sched_sleep_current_until(time_ticks() + 1);
}
static void storage_complete(void)
{
    struct task *task = storage_waiter;
    storage_waiter = NULL;
    if (task) sched_wake_interruptible(task);
}
void storage_set_io_async_context(bool enabled) { assert(execution_lock_depth);(void)enabled; }
void storage_release_task_io(uint32_t pid) { assert(execution_lock_depth && pid==50);++release_calls; }
void arch_set_user_fs(uint64_t fs) { (void)fs;assert(execution_lock_depth); }
bool ptrace_syscall_enter(struct task *task, struct trap_frame *frame)
{ assert(task && !task->ptrace_tracer_pid && frame); return false; }
bool ptrace_syscall_exit(struct task *task)
{ assert(task && !task->ptrace_tracer_pid); return false; }
struct task_file *task_file_for_fd(struct task *task, int fd)
{
    assert(task && fd == 7 && waited_pidfd.kind == TASK_FILE_KIND_PIDFD);
    return &waited_pidfd;
}
struct task_file *task_file_get(struct task_file *file)
{
    assert(file == &waited_pidfd);
    ++file->references;
    return file;
}
void task_release_syscall_file(struct task *task)
{
    if (task && task->syscall_file) {
        assert(task->syscall_file == &waited_pidfd && waited_pidfd.references == 1);
        --waited_pidfd.references;
        task->syscall_file = NULL;
    }
}
int64_t syscall_dispatch_regs(struct task *task,uint64_t nr,uint64_t a0,uint64_t a1,uint64_t a2,
                              uint64_t a3,uint64_t a4,uint64_t a5)
{ assert(task && execution_lock_depth);return syscall_legacy_process(nr,a0,a1,a2,a3,a4,a5); }
struct task *syscall_dispatch_frame(struct trap_frame *frame);

static void check_swap_output_wait(void)
{
    struct task *parent=wait_fixture_task(50),*child=wait_fixture_task(51);
    struct task *table[]={parent,child};install_tasks(table,2);current_pid[0]=50;current_task[0]=parent;
    parent->state=TASK_RUNNING;parent->running_cpu=0;parent->as.cr3=0x1000;
    parent->stack_low=0x700000;parent->stack_top=0x710000;
    child->parent_pid=50;child->state=TASK_EXITED;child->exit_code=7;
    child->flags|=TASK_FLAG_RESOURCES_RELEASED;int status=-1;
    struct trap_frame frame={.rax=LINUX_SYS_WAIT4,.rdi=51,.rsi=(uintptr_t)&status,
                             .rip=0x400002,.rsp=0x708000,.cs=RELIEFNT_USER_CS,
                             .ss=RELIEFNT_USER_DS,.rflags=1ULL<<9};
    swapped=(uintptr_t)&status;contended=true;
    assert(!syscall_dispatch_frame(&frame));
    assert(!execution_lock_depth && parent->state==TASK_BLOCKED && parent->wake_tick==101);
    assert(frame.rax==LINUX_SYS_WAIT4 && frame.rip==0x400000 && child->pid==51 && status==-1);
    contended=false;storage_complete();assert(parent->state==TASK_READY);
    parent->state=TASK_RUNNING;sched_resched_pending[0]=0;frame.rip+=2;
    assert(syscall_dispatch_frame(&frame)==parent);
    assert(!execution_lock_depth && frame.rax==51 && frame.rip==0x400002);
    assert(!child->pid && status==(7<<8) && release_calls==1);
    free(parent);free(child);
}

static struct trap_frame wait_frame(uint64_t nr, struct task *waiter)
{
    current_pid[0] = waiter->pid;
    current_task[0] = waiter;
    waiter->state = TASK_RUNNING;
    waiter->running_cpu = 0;
    waiter->as.cr3 = 0x1000;
    waiter->stack_low = 0x700000;
    waiter->stack_top = 0x710000;
    sched_resched_pending[0] = 0;
    return (struct trap_frame){.rax = nr, .rip = 0x400002, .rsp = 0x708000,
                               .cs = RELIEFNT_USER_CS, .ss = RELIEFNT_USER_DS,
                               .rflags = 1ULL << 9};
}

static void check_child_exit_wait(void)
{
    struct task *parent = wait_fixture_task(50), *child = wait_fixture_task(51);
    struct task *peer = wait_fixture_task(52), *unrelated = wait_fixture_task(53);
    peer->tgid = unrelated->tgid = 50;
    unrelated->state = TASK_BLOCKED; /* A sibling blocked on a different operation. */
    struct task *table[] = {parent, child, peer, unrelated};
    install_tasks(table, 4);
    child->parent_pid = 50;
    parent->blocked_signals = peer->blocked_signals = unrelated->blocked_signals =
        1ULL << (LINUX_SIGCHLD - 1);
    (void)wait_frame(LINUX_SYS_WAIT4, peer);
    assert(sched_wait_reap(peer->pid, 51, LINUX_WEXITED | SCHED_WAIT_BLOCK, NULL, NULL) ==
           KERNEL_SYSCALL_BLOCKED);
    peer->running_cpu = SCHED_CPU_NONE;

    int status = -1;
    struct trap_frame frame = wait_frame(LINUX_SYS_WAIT4, parent);
    frame.rdi = 51;
    frame.rsi = (uintptr_t)&status;
    assert(!syscall_dispatch_frame(&frame));
    assert(parent->state == TASK_BLOCKED);
    storage_complete();
    assert(parent->state == TASK_BLOCKED && !parent->wake_tick);
    assert(frame.rax == LINUX_SYS_WAIT4 && frame.rip == 0x400000 && status == -1);

    sched_exit(child->pid, 9);
    assert(parent->state == TASK_READY && peer->state == TASK_READY &&
           unrelated->state == TASK_BLOCKED);
    assert(sched_task_pending(parent) & (1ULL << (LINUX_SIGCHLD - 1)));
    parent->state = TASK_RUNNING;
    sched_resched_pending[0] = 0;
    frame.rip += 2;
    assert(syscall_dispatch_frame(&frame) == parent);
    assert(frame.rax == 51 && !child->pid && status == (9 << 8));
    assert(!sched_wait_reap(peer->pid, 51, LINUX_WEXITED, NULL, NULL));
    free(parent); free(child); free(peer); free(unrelated);
}

static void check_child_stop_wait(void)
{
    struct task *parent = wait_fixture_task(50), *child = wait_fixture_task(51);
    struct task *table[] = {parent, child};
    struct linux_siginfo info = {0};
    uint64_t candidates = 0;
    fair_candidates = &candidates;
    install_tasks(table, 2);
    child->parent_pid = 50;
    sched_task_actions(parent)[LINUX_SIGCHLD].handler = 1; /* Explicit SIG_IGN. */

    struct trap_frame frame = wait_frame(LINUX_SYS_WAITID, parent);
    frame.rdi = LINUX_P_PID;
    frame.rsi = 51;
    frame.rdx = (uintptr_t)&info;
    frame.r10 = LINUX_WSTOPPED | LINUX_WNOWAIT;
    assert(!syscall_dispatch_frame(&frame) && parent->state == TASK_BLOCKED);
    storage_complete();
    assert(parent->state == TASK_BLOCKED);

    current_pid[0] = child->pid;
    current_task[0] = child;
    parent->running_cpu = SCHED_CPU_NONE;
    child->running_cpu = 0;
    child->state = TASK_RUNNING;
    execution_lock_depth = 1;
    sched_signal_job_control(child->pid, LINUX_SIGSTOP);
    assert(parent->state == TASK_BLOCKED && child->state == TASK_STOPPED);
    assert(!sched_select_next_user());
    execution_lock_depth = 0;
    assert(child->running_cpu == SCHED_CPU_NONE && parent->state == TASK_READY);
    assert(!sched_task_pending(parent));

    (void)wait_frame(LINUX_SYS_WAITID, parent);
    frame.rip += 2;
    assert(syscall_dispatch_frame(&frame) == parent);
    assert(frame.rax == 0 && info.fields.child.pid == 51 && info.code == 5);
    assert(info.fields.child.status == LINUX_SIGSTOP && child->child_event == TASK_CHILD_EVENT_STOPPED);
    fair_candidates = NULL;
    free(parent); free(child);
}

static void check_pidfd_wait(void)
{
    struct task *parent = wait_fixture_task(50), *child = wait_fixture_task(51);
    struct task *table[] = {parent, child};
    install_tasks(table, 2);
    child->parent_pid = 50;
    child->state = TASK_STOPPED;
    sched_task_identity_bind(child, sched_task_identity_prepare());
    struct task_identity *identity = child->identity_token;
    uint64_t ino;
    assert(!sched_task_pidfd_get(identity, &ino));
    waited_pidfd = (struct task_file){.kind = TASK_FILE_KIND_PIDFD,
        .aux = (uintptr_t)identity, .aux2 = ino, .flags = LINUX_O_NONBLOCK};

    struct linux_siginfo info = {.signo = 99};
    struct trap_frame frame = wait_frame(LINUX_SYS_WAITID, parent);
    frame.rdi = LINUX_P_PIDFD;
    frame.rsi = 7;
    frame.rdx = (uintptr_t)&info;
    frame.r10 = LINUX_WCONTINUED;
    assert(syscall_dispatch_frame(&frame) == parent && (int64_t)frame.rax == -LINUX_EAGAIN);
    assert(!info.signo && parent->state == TASK_RUNNING);

    frame.rax = LINUX_SYS_WAITID;
    frame.r10 |= LINUX_WNOHANG;
    info.signo = 99;
    assert(syscall_dispatch_frame(&frame) == parent && !frame.rax && !info.signo);

    frame.rax = LINUX_SYS_WAITID;
    frame.r10 = LINUX_WCONTINUED;
    waited_pidfd.flags = 0;
    assert(!syscall_dispatch_frame(&frame));
    storage_complete();
    assert(parent->state == TASK_BLOCKED && !parent->wake_tick && waited_pidfd.references == 1);

    execution_lock_depth = 1;
    sched_signal_job_control(child->pid, 18); /* SIGCONT */
    execution_lock_depth = 0;
    assert(parent->state == TASK_READY);
    (void)wait_frame(LINUX_SYS_WAITID, parent);
    frame.rip += 2;
    assert(syscall_dispatch_frame(&frame) == parent && !frame.rax);
    assert(info.fields.child.pid == 51 && info.fields.child.status == 18 && info.code == 6);
    assert(child->child_event == TASK_CHILD_EVENT_NONE && waited_pidfd.references == 0);
    waited_pidfd = (struct task_file){0};
    sched_task_identity_detach(child);
    sched_task_pidfd_put(identity);
    free(parent); free(child);
}

int main(void)
{
    check_swap_output_wait();
    check_child_exit_wait();
    check_child_stop_wait();
    check_pidfd_wait();
    puts("PASS wait frame: real child wakeups, masked/ignored SIGCHLD, WNOWAIT and pidfd");
    return 0;
}
