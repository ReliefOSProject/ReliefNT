/* SPDX-License-Identifier: Apache-2.0 */
#define main task_exit_fixture_main
#include "task_exit_logging_test.c"
#undef main
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/errno.h>
#include <linux/wait.h>

struct test_user_regs {
    uint64_t r15, r14, r13, r12, rbp, rbx;
    uint64_t r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi;
    uint64_t orig_rax, rip, cs, eflags, rsp, ss;
    uint64_t fs_base, gs_base, ds, es, fs, gs;
};

struct test_iovec { uint64_t base, length; };

uint64_t mm_total_memory_kib(void) { return 65536; }
bool address_space_create(struct address_space *as) { as->cr3 = 0x2000; return true; }
bool address_space_map_user_stack(struct address_space *as, uint64_t top)
{ assert(as->cr3 && top); return true; }
bool address_space_clone_cow(struct address_space *from, struct address_space *to)
{ assert(from->cr3 && !to->cr3); return address_space_create(to); }
int mm_context_ensure_generation(struct address_space *as, uint64_t *generation)
{ assert(as->cr3 && !scheduler_lock_depth); *generation = 1; return 0; }
void arch_fpu_task_init(void *state) { assert(state); }
void arch_fpu_save(void *state) { assert(state); }
static uint64_t fpu_features;
uint32_t arch_fpu_state_size(void)
{ return fpu_features ? 832u : RELIEFNT_FPU_LEGACY_STATE_SIZE; }
uint64_t arch_fpu_xstate_mask(void) { return fpu_features; }
uint32_t arch_fpu_mxcsr_mask(void) { return 0xffbfu; }
bool user_range_writable(uint64_t address, uint64_t length)
{ (void)address; (void)length; return false; }
bool address_space_user_page_writable(const struct address_space *as, uint64_t address)
{ (void)as; (void)address; abort(); }
bool address_space_handle_cow_fault(struct address_space *as, uint64_t address)
{ (void)as; (void)address; abort(); }
int syscall_clone_task_files(const struct task *parent, struct task *child)
{ (void)parent; (void)child; return 0; }
int task_sysv_sem_clone(struct task *parent, struct task *child, uint64_t flags)
{ (void)parent; (void)child; (void)flags; return 0; }
void task_groups_retain(struct task_groups *groups) { assert(!groups); }
void storage_inode_retain(struct storage_inode_ref *inode) { assert(!inode); }
int storage_inode_deny_write(struct storage_inode_ref *inode) { assert(!inode); return -EIO; }
struct task_file *task_file_get(struct task_file *file) { assert(!file); return NULL; }
int device_mapping_get(struct device_mapping *mapping) { (void)mapping; abort(); }
int device_mapping_retain_range(struct device_mapping *mapping, uint64_t offset, uint64_t length)
{ (void)mapping; (void)offset; (void)length; abort(); }
int sysv_shm_vma_clone(struct task *task, struct task_vma *dst, const struct task_vma *src)
{ assert(task && dst && src && !src->sysv_shm_attachment); return 0; }

extern int64_t syscall_ptrace(struct task *, uint64_t, uint64_t, uint64_t, uint64_t);
extern bool ptrace_syscall_enter(struct task *, struct trap_frame *);
extern bool ptrace_syscall_exit(struct task *);
extern bool ptrace_trap(struct task *, struct trap_frame *);
extern bool ptrace_exec_event(struct task *);

int user_copy_to_task(struct task *task, uint64_t address, const void *source, uint64_t size)
{
    if (!task || (!address && size)) return -EFAULT;
    memcpy((void *)(uintptr_t)address, source, (size_t)size);
    return 0;
}

int user_copy_from_task(struct task *task, void *destination, uint64_t address, uint64_t size)
{
    if (!task || (!address && size)) return -EFAULT;
    memcpy(destination, (const void *)(uintptr_t)address, (size_t)size);
    return 0;
}

int user_ptrace_write_task(struct task *task, uint64_t address,
                           const void *source, uint64_t size)
{
    if (!task || (!address && size)) return -EFAULT;
    memcpy((void *)(uintptr_t)address, source, (size_t)size);
    return 0;
}

static struct task *create_child(struct task *parent, const char *name)
{
    int64_t pid = sched_create_user_task(name, RELIEFNT_USER_BASE, USER_STACK_TOP,
                                         parent ? parent->pid : 0, 0);
    assert(pid > 0 && !sched_publish_user_task((uint32_t)pid));
    return sched_find((uint32_t)pid);
}

static void reap_child(struct task *parent, struct task *child)
{
    uint32_t global_pid = child->pid;
    uint32_t visible_pid = pid_namespace_task_nr(child, parent->pid_ns);
    assert(visible_pid);
    sched_exit(global_pid, 0);
    current_task[0] = parent;
    current_pid[0] = parent->pid;
    assert(sched_wait_reap(parent->pid, (int32_t)visible_pid, LINUX_WEXITED, NULL, NULL) ==
           visible_pid);
}

static void check_pid_namespace(struct task *parent)
{
    int64_t init_pid = sched_clone_current(&parent->frame, CLONE_NEWPID | 17u, 0, 0, 0, 0);
    assert(init_pid > 0);
    struct task *init = sched_find((uint32_t)init_pid);
    assert(init && init->pid_ns && pid_namespace_task_nr(init, init->pid_ns) == 1);
    assert(pid_namespace_task_nr(init, parent->pid_ns) == (uint32_t)init_pid);

    current_task[0] = init;
    current_pid[0] = init->pid;
    int64_t child_pid = sched_clone_current(&init->frame, 17u, 0, 0, 0, 0);
    assert(child_pid == 2);
    uint32_t child_global_pid = pid_namespace_translate_pid(init->pid_ns,
                                                              (uint32_t)child_pid, false);
    struct task *child = sched_find(child_global_pid);
    assert(child && pid_namespace_tgid_nr(child, init->pid_ns) == 2);
    assert(pid_namespace_find_task(init->pid_ns, 2, false) == child);
    assert(!pid_namespace_find_task(parent->pid_ns, 2, false));
    assert(!sched_task_pid_namespace_join(init, init->pid_ns));

    reap_child(init, child);
    reap_child(parent, init);
    puts("PASS PID namespaces: nested allocation, parent visibility and wait/reap");
}

static void check_ptrace(struct task *tracer)
{
    struct task *tracee = create_child(tracer, "ptracee");
    tracee->frame.rip = RELIEFNT_USER_BASE + 0x1000;
    tracee->frame.rsp = USER_STACK_TOP - 16;
    tracee->frame.rflags = 0x202;
    tracee->frame.rax = 41;
    tracee->gs_base = RELIEFNT_USER_BASE;
    tracee->gs_selector = RELIEFNT_USER_DS;

    const uint64_t options = LINUX_PTRACE_O_TRACESYSGOOD | LINUX_PTRACE_O_TRACEEXEC;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SEIZE, tracee->pid, 0, options));
    tracee->running_cpu = 0;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_INTERRUPT, tracee->pid, 0, 0));
    assert(tracee->state == TASK_STOPPED);
    assert(sched_wait_reap(tracer->pid, (int32_t)tracee->pid, LINUX_WSTOPPED,
                           NULL, NULL) == -RELIEFOS_EAGAIN);
    tracee->running_cpu = SCHED_CPU_NONE;

    struct test_user_regs regs;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_GETREGS, tracee->pid, 0,
                           (uint64_t)(uintptr_t)&regs));
    assert(regs.rax == 41 && regs.rip == tracee->frame.rip);
    assert(regs.gs_base == RELIEFNT_USER_BASE && regs.gs == RELIEFNT_USER_DS);
    assert(syscall_ptrace(tracer, LINUX_PTRACE_POKEUSER, tracee->pid,
                          __builtin_offsetof(struct test_user_regs, gs_base),
                          UINT64_MAX) == -LINUX_EIO);
    regs.rax = 73;
    regs.rip += 8;
    regs.gs_base += 0x1000;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SETREGS, tracee->pid, 0,
                           (uint64_t)(uintptr_t)&regs));
    assert(tracee->frame.rax == 73 && tracee->frame.rip == regs.rip);
    assert(tracee->gs_base == regs.gs_base && tracee->gs_restore_pending);
    uint64_t peek_word = 0;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_PEEKUSER, tracee->pid,
                           __builtin_offsetof(struct test_user_regs, rax),
                           (uint64_t)(uintptr_t)&peek_word));
    assert(peek_word == 73);
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_POKEUSER, tracee->pid,
                           __builtin_offsetof(struct test_user_regs, rax), 91));
    assert(tracee->frame.rax == 91);
    assert(syscall_ptrace(tracer, LINUX_PTRACE_PEEKUSER, tracee->pid, 1, 0) == -LINUX_EIO);
    assert(syscall_ptrace(tracer, LINUX_PTRACE_SETOPTIONS, tracee->pid, 0,
                          LINUX_PTRACE_O_TRACESECCOMP) == -LINUX_EINVAL);

    struct test_iovec iov = {(uint64_t)(uintptr_t)&regs, sizeof(regs)};
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_GETREGSET, tracee->pid,
                           LINUX_NT_PRSTATUS, (uint64_t)(uintptr_t)&iov));
    assert(iov.length == sizeof(regs) && regs.rax == 91);

    uint8_t fpstate[RELIEFNT_FPU_STATE_MAX_SIZE] = {0};
    iov = (struct test_iovec){(uintptr_t)fpstate, sizeof(fpstate)};
    assert(syscall_ptrace(tracer, LINUX_PTRACE_GETREGSET, tracee->pid,
                          LINUX_NT_X86_XSTATE, (uintptr_t)&iov) == -LINUX_ENODEV);
    fpu_features = 7;
    memset(sched_task_fpu_state(tracee), 0, sizeof(fpstate));
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_GETREGSET, tracee->pid,
                           LINUX_NT_X86_XSTATE, (uintptr_t)&iov));
    assert(iov.length == arch_fpu_state_size() && fpstate[464] == 7 && fpstate[0] == 0x7f);
    fpstate[512] = 7;
    fpstate[576] = 0x42;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SETREGSET, tracee->pid,
                           LINUX_NT_X86_XSTATE, (uintptr_t)&iov));
    fpstate[520] = 0x80;
    fpstate[576] = 0xff;
    assert(syscall_ptrace(tracer, LINUX_PTRACE_SETREGSET, tracee->pid,
                          LINUX_NT_X86_XSTATE, (uintptr_t)&iov) == -LINUX_EINVAL);
    assert(sched_task_fpu_state(tracee)[576] == 0x42);
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_GETFPREGS, tracee->pid, 0, (uintptr_t)fpstate));
    fpstate[160] = 0xf3;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SETFPREGS, tracee->pid, 0, (uintptr_t)fpstate));
    assert(sched_task_fpu_state(tracee)[160] == 0xf3 && sched_task_fpu_state(tracee)[576] == 0x42);
    fpu_features = 0;

    uint64_t memory_word = UINT64_MAX;
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_PEEKDATA, tracee->pid,
                           (uint64_t)(uintptr_t)&memory_word, (uint64_t)(uintptr_t)&peek_word));
    assert(peek_word == UINT64_MAX);
    assert(syscall_ptrace(tracer, LINUX_PTRACE_PEEKDATA, tracee->pid,
                          (uint64_t)(uintptr_t)&memory_word, 0) == -LINUX_EFAULT);
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_POKEDATA, tracee->pid,
                           (uint64_t)(uintptr_t)&memory_word, 0xfedcba9876543210ULL));
    assert(memory_word == 0xfedcba9876543210ULL);

    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SINGLESTEP, tracee->pid, 0, 0));
    assert(tracee->state == TASK_READY && (tracee->frame.rflags & (1u << 8)));
    struct kernel_signal_action *sigchld = &sched_task_actions(tracer)[LINUX_SIGCHLD];
    struct kernel_signal_action saved_action = *sigchld;
    sigchld->handler = 1; /* Trace waits must not depend on signal delivery. */
    current_task[0] = tracer;
    current_pid[0] = tracer->pid;
    tracer->state = TASK_RUNNING;
    assert(sched_wait_reap(tracer->pid, (int32_t)tracee->pid,
                           LINUX_WEXITED | SCHED_WAIT_BLOCK, NULL, NULL) ==
           KERNEL_SYSCALL_BLOCKED);
    assert(ptrace_trap(tracee, &tracee->frame) && tracee->state == TASK_STOPPED);
    assert(tracer->state == TASK_READY && !tracer->wake_tick);
    *sigchld = saved_action;
    int status = 0;
    assert(sched_wait_reap(tracer->pid, (int32_t)tracee->pid, LINUX_WSTOPPED,
                           &status, NULL) == tracee->pid);
    assert(status == ((LINUX_SIGTRAP << 8) | 0x7f));

    assert(!syscall_ptrace(tracer, LINUX_PTRACE_DETACH, tracee->pid, 0, 0));
    assert(!tracee->ptrace_tracer_pid && tracee->state == TASK_READY);
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SEIZE, tracee->pid, 0, options));
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_INTERRUPT, tracee->pid, 0, 0));
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SYSCALL, tracee->pid, 0, 0));
    tracee->frame.rax = LINUX_SYS_GETPID;
    tracee->frame.rip = RELIEFNT_USER_BASE + 0x2000;
    assert(ptrace_syscall_enter(tracee, &tracee->frame));
    assert(tracee->state == TASK_STOPPED && tracee->frame.rip == RELIEFNT_USER_BASE + 0x1ffe);
    assert(sched_wait_reap(tracer->pid, (int32_t)tracee->pid, LINUX_WSTOPPED,
                           &status, NULL) == tracee->pid);
    assert(status == (((LINUX_SIGTRAP | 0x80) << 8) | 0x7f));

    assert(!syscall_ptrace(tracer, LINUX_PTRACE_SYSCALL, tracee->pid, 0, 0));
    tracee->frame.rip = RELIEFNT_USER_BASE + 0x2000;
    assert(!ptrace_syscall_enter(tracee, &tracee->frame));
    tracee->frame.rax = 0;
    assert(ptrace_syscall_exit(tracee) && tracee->state == TASK_STOPPED);
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_CONT, tracee->pid, 0, 0));
    assert(ptrace_exec_event(tracee) && tracee->state == TASK_STOPPED);
    assert(tracee->ptrace_event == LINUX_PTRACE_EVENT_EXEC);
    assert(!syscall_ptrace(tracer, LINUX_PTRACE_DETACH, tracee->pid, 0, 0));

    reap_child(tracer, tracee);
    puts("PASS ptrace: seize, interrupt, registers, memory, syscall stops, single-step, exec and detach");
}

static void poll_traced_exit(void)
{
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    sched_cleanup_poll(task_count);
    kernel_execution_unlock_irqrestore(flags);
}

bool kernel_execution_is_outermost(void)
{
    return execution_lock_depth == 1;
}

static void check_ptrace_exit(struct task *tracer)
{
    const unsigned requests[] = {LINUX_PTRACE_CONT, LINUX_PTRACE_DETACH,
        LINUX_PTRACE_SYSCALL, LINUX_PTRACE_SINGLESTEP};
    for (unsigned i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        struct task *tracee = create_child(tracer, "trace-exit");
        assert(!syscall_ptrace(tracer, LINUX_PTRACE_SEIZE, tracee->pid, 0,
                               LINUX_PTRACE_O_TRACEEXIT));
        tracee->frame.rax = 42;
        tracee->running_cpu = 1;
        unsigned releases = file_releases;
        sched_exit(tracee->pid, 23);
        assert(tracee->ptrace_exit_pending && tracee->state == TASK_BLOCKED);
        poll_traced_exit();
        assert(!tracee->ptrace_stopped && !tracee->ptrace_exit_reported);
        assert(file_releases == releases);
        tracee->running_cpu = SCHED_CPU_NONE;
        poll_traced_exit();
        assert(tracee->ptrace_stopped && tracee->ptrace_exit_reported);
        assert(tracee->ptrace_event == LINUX_PTRACE_EVENT_EXIT);
        assert(tracee->ptrace_event_message == (23u << 8));
        int status;
        assert(sched_wait_reap(tracer->pid, tracee->pid, LINUX_WEXITED, &status, NULL)
               == tracee->pid);
        assert(status == ((LINUX_PTRACE_EVENT_EXIT << 16) | (LINUX_SIGTRAP << 8) | 0x7f));
        struct test_user_regs regs;
        assert(!syscall_ptrace(tracer, LINUX_PTRACE_GETREGS, tracee->pid, 0, (uintptr_t)&regs));
        assert(regs.rax == 42);
        sched_release_task_resources(tracee);
        sched_exit(tracee->pid, 99);
        poll_traced_exit();
        assert(tracee->exit_code == 23 && tracee->ptrace_stopped && file_releases == releases);
        assert(!syscall_ptrace(tracer, requests[i], tracee->pid, 0, 15));
        assert(tracee->state == TASK_BLOCKED && !(tracee->frame.rflags & (1u << 8)));
        poll_traced_exit();
        assert(tracee->state == TASK_EXITED && !tracee->ptrace_exit_pending);
        assert(tracee->exit_code == 23);
        assert(sched_wait_reap(tracer->pid, tracee->pid, LINUX_WEXITED, &status, NULL) > 0);
        assert(status == (23 << 8));
    }
    puts("PASS ptrace: quiescent pre-exit stop, retained resources, resume modes and detach");
}

int main(void)
{
    next_pid = 500;
    int64_t root_pid = sched_create_user_task("test-root", RELIEFNT_USER_BASE,
                                               USER_STACK_TOP, 0, 0);
    assert(root_pid > 1 && !sched_publish_user_task((uint32_t)root_pid));
    struct task *root = sched_find((uint32_t)root_pid);
    assert(root);
    current_task[0] = root;
    current_pid[0] = root->pid;

    check_pid_namespace(root);
    check_ptrace(root);
    check_ptrace_exit(root);

    sched_exit(root->pid, 0);
    sched_quiesce_exited_current();
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    sched_release_task_resources(root);
    kernel_execution_unlock_irqrestore(flags);
    for (uint32_t i = 0; i < task_count; ++i) {
        sched_task_identity_detach(tasks[i]);
        free(tasks[i]);
    }
    free(tasks);
    tasks = NULL;
    current_task[0] = NULL;
    puts("PASS Linux process tracing and PID namespace host ABI fixture");
    return 0;
}
