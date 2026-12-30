/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <reliefnt/landlock.h>
#include "internal.h"
#include <reliefnt/arch.h>
#include <reliefnt/usercopy.h>
#include <linux/user_namespace.h>
#include <linux/pid_namespace.h>
#include <reliefnt/x86_user.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/signal.h>

extern raw_spinlock_t scheduler_lock;

_Static_assert(sizeof(struct linux_user_regs) == 216, "Linux x86-64 user_regs_struct");

struct ptrace_iovec { uint64_t base, length; };

enum {
    X86_USER_DEBUG_OFFSET = 848,
    X86_USER_SIZE = 912,
    X86_FXSAVE_MXCSR = 24,
    X86_FXSAVE_XMM = 160,
    X86_FXSAVE_RESERVED = 416,
    X86_XSAVE_FEATURES = 464,
    X86_XSAVE_HEADER = 512,
    X86_XSAVE_YMM = 576,
};

/** @brief Require Landlock ancestry, target-scoped capability or matching IDs.
 * @param tracer Borrowed execution-owned debugger.
 * @param tracee Stable target task and credentials.
 * @return True when both domain isolation and ordinary ptrace authorization pass. */
static bool ptrace_may_access(const struct task_struct *tracer, const struct task_struct *tracee)
{
    if (!tracer || !tracee || !landlock_ptrace_allowed(tracer, tracee)) return false;
    if (task_ns_capable(tracer, tracee->user_ns, CAP_SYS_PTRACE)) return true;
    return tracer->user_ns == tracee->user_ns &&
        !(tracee->cap_permitted & ~tracer->cap_permitted) &&
        tracer->uid == tracee->uid && tracer->euid == tracee->euid &&
        tracer->suid == tracee->suid && tracer->gid == tracee->gid &&
        tracer->egid == tracee->egid && tracer->sgid == tracee->sgid &&
        !sched_task_mm(tracee)->nondumpable;
}

/** @copydoc x86_user_regs_export */
void x86_user_regs_export(const struct task_struct *task, struct linux_user_regs *regs)
{
    const struct trap_frame *frame = &task->frame;
    *regs = (struct linux_user_regs){
        .r15=frame->r15, .r14=frame->r14, .r13=frame->r13, .r12=frame->r12,
        .rbp=frame->rbp, .rbx=frame->rbx, .r11=frame->r11, .r10=frame->r10,
        .r9=frame->r9, .r8=frame->r8, .rax=frame->rax, .rcx=frame->rcx,
        .rdx=frame->rdx, .rsi=frame->rsi, .rdi=frame->rdi,
        .orig_rax=task->ptrace_orig_rax, .rip=frame->rip, .cs=frame->cs,
        .eflags=frame->rflags, .rsp=frame->rsp, .ss=frame->ss,
        .fs_base=task->fs_base, .gs_base=task->gs_base, .gs=task->gs_selector,
    };
}

/** @brief Store register changes for application when the stopped task resumes.
 * @param task Stopped tracee under execution ownership.
 * @param regs Validated kernel copy of the tracer's register set.
 * @return Zero or -EIO; invalid addresses leave the tracee unchanged.
 */
static int ptrace_regs_write(struct task_struct *task, const struct linux_user_regs *regs)
{
    if (regs->rip < RELIEFNT_USER_BASE || regs->rip >= RELIEFNT_USER_TOP ||
        regs->rsp < RELIEFNT_USER_BASE || regs->rsp >= RELIEFNT_USER_TOP ||
        regs->fs_base >= RELIEFNT_USER_TOP || regs->gs_base >= RELIEFNT_USER_TLS_LIMIT)
        return -LINUX_EIO;
    struct trap_frame *frame = &task->frame;
    frame->r15=regs->r15; frame->r14=regs->r14; frame->r13=regs->r13;
    frame->r12=regs->r12; frame->rbp=regs->rbp; frame->rbx=regs->rbx;
    frame->r11=regs->r11; frame->r10=regs->r10; frame->r9=regs->r9;
    frame->r8=regs->r8; frame->rax=regs->rax; frame->rcx=regs->rcx;
    frame->rdx=regs->rdx; frame->rsi=regs->rsi; frame->rdi=regs->rdi;
    task->ptrace_orig_rax=regs->orig_rax;
    frame->rip=regs->rip; frame->rsp=regs->rsp;
    /* Linux's x86 ptrace path sanitizes privileged RFLAGS bits on copyout. */
    frame->rflags=(regs->eflags & 0x0000000000254dd5ULL) | 0x202ULL;
    task->fs_base=regs->fs_base;
    if (task->gs_base != regs->gs_base) {
        task->gs_base = regs->gs_base;
        task->gs_restore_pending = true;
    }
    return 0;
}

/** @brief Make a trace stop visible to wait and save its siginfo and message.
 * @param task Live tracee with an attached tracer under scheduler_lock.
 * @param signal_number Signal reported in the wait status.
 * @param syscall_stop True for a syscall boundary. @param event Linux event number.
 * @param code Base siginfo code. @param message Linux PTRACE_GETEVENTMSG value.
 */
static void ptrace_stop_locked(struct task_struct *task, int signal_number, bool syscall_stop,
                               uint32_t event, int code, uint64_t message)
{
    sched_task_set_state_locked(task, TASK_STOPPED);
    task->ptrace_stopped = true;
    task->ptrace_signal_stopped = false;
    task->wake_tick = 0;
    task->stop_signal = (uint32_t)signal_number;
    task->child_event = TASK_CHILD_EVENT_STOPPED;
    task->ptrace_stop_syscall = syscall_stop;
    task->ptrace_event = event;
    task->ptrace_trap_code = code;
    task->ptrace_event_message = message;
    if (task->running_cpu == UINT32_MAX) sched_child_wait_notify_locked(task);
    sched_request_reschedule_all_online();
}

/** @copydoc ptrace_notify_stop */
void ptrace_notify_stop(uint32_t tracer_pid)
{
    if (tracer_pid) (void)sched_signal_user_process_info(tracer_pid, LINUX_SIGCHLD, NULL);
}

/** @brief Publish a stop at a regular trap boundary.
 * @param task Live tracee. @param signal_number Reported stop signal.
 * @param syscall_stop True for a syscall boundary. @param event Linux event.
 * @param code Siginfo code. @param message Event-specific value for the tracer.
 * @return True when the stopped state was published and its tracer notified.
 */
static bool ptrace_stop(struct task_struct *task, int signal_number, bool syscall_stop,
                        uint32_t event, int code, uint64_t message)
{
    uint32_t tracer_pid = 0;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (task->ptrace_tracer_pid && task->state != TASK_EXITED && !task->ptrace_exit_pending) {
        ptrace_stop_locked(task, signal_number, syscall_stop, event, code, message);
        tracer_pid = task->ptrace_tracer_pid;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    ptrace_notify_stop(tracer_pid);
    return tracer_pid != 0;
}

/** @copydoc ptrace_signal_stop */
bool ptrace_signal_stop(struct task_struct *task, const struct linux_siginfo *info)
{
    if (!task || !info || info->signo == LINUX_SIGKILL) return false;
    uint64_t flags;
    uint32_t tracer_pid = 0;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (task->ptrace_tracer_pid && task->state != TASK_EXITED && !task->ptrace_exit_pending) {
        ptrace_stop_locked(task, info->signo, false, 0, info->code, 0);
        task->ptrace_signal_info = *info;
        task->ptrace_signal_stopped = true;
        tracer_pid = task->ptrace_tracer_pid;
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    ptrace_notify_stop(tracer_pid);
    return tracer_pid != 0;
}

/** @copydoc ptrace_fork_locked */
uint32_t ptrace_fork_locked(struct task_struct *parent, struct task_struct *child, uint64_t flags)
{
    if (!parent->ptrace_tracer_pid || (flags & CLONE_UNTRACED)) return 0;

    uint32_t event = LINUX_PTRACE_EVENT_CLONE;
    if (flags & CLONE_VFORK) event = LINUX_PTRACE_EVENT_VFORK;
    else if ((flags & CSIGNAL) == LINUX_SIGCHLD) event = LINUX_PTRACE_EVENT_FORK;
    if (!(parent->ptrace_options & (1u << event))) return 0;

    const struct task_struct *tracer = sched_find(parent->ptrace_tracer_pid);
    if (!tracer) return 0;
    uint32_t child_pid = pid_namespace_task_nr(child, tracer->pid_ns);
    if (!child_pid) return 0;
    child->ptrace_tracer_pid = parent->ptrace_tracer_pid;
    child->ptrace_options = parent->ptrace_options;
    child->ptrace_seized = parent->ptrace_seized;
    ptrace_stop_locked(child, child->ptrace_seized ? LINUX_SIGTRAP : LINUX_SIGSTOP,
        false, child->ptrace_seized ? LINUX_PTRACE_EVENT_STOP : 0, LINUX_SI_KERNEL, 0);
    if (!child->ptrace_seized) {
        child->ptrace_signal_stopped = true;
        child->ptrace_signal_info = (struct linux_siginfo){
            .signo = LINUX_SIGSTOP, .code = LINUX_SI_USER};
    }
    ptrace_stop_locked(parent, LINUX_SIGTRAP, false, event, LINUX_SI_KERNEL, child_pid);
    return parent->ptrace_tracer_pid;
}

/** @brief Publish pending vfork and syscall-exit stops in Linux return order.
 * @param task Resuming tracee under scheduler_lock.
 * @return True if the tracee stopped again before it can return to userspace.
 */
static bool ptrace_pending_stop_locked(struct task_struct *task)
{
    if (task->vfork_child || task->ptrace_exit_pending) return false;
    if (task->ptrace_vfork_done_pid) {
        uint32_t pid = task->ptrace_vfork_done_pid;
        task->ptrace_vfork_done_pid = 0;
        ptrace_stop_locked(task, LINUX_SIGTRAP, false, LINUX_PTRACE_EVENT_VFORK_DONE,
                           LINUX_SI_KERNEL, pid);
        return true;
    }
    if (!task->ptrace_wait_syscall_exit) return false;
    task->ptrace_wait_syscall_exit = false;
    if (!task->ptrace_syscall) return false;
    ptrace_stop_locked(task, LINUX_SIGTRAP, true, 0, LINUX_SI_KERNEL, 0);
    return true;
}

/** @copydoc ptrace_vfork_done_locked */
uint32_t ptrace_vfork_done_locked(struct task_struct *parent, struct task_struct *child)
{
    if (!parent->ptrace_tracer_pid || parent->state == TASK_EXITED ||
        parent->ptrace_exit_pending) return 0;
    if (parent->ptrace_options & LINUX_PTRACE_O_TRACEVFORKDONE) {
        const struct task_struct *tracer = sched_find(parent->ptrace_tracer_pid);
        if (tracer)
            parent->ptrace_vfork_done_pid = pid_namespace_task_nr(child, tracer->pid_ns);
    }
    return parent->state == TASK_BLOCKED && ptrace_pending_stop_locked(parent)
        ? parent->ptrace_tracer_pid : 0;
}

/** @brief Stop at a traced syscall entry and rewind the saved syscall frame. */
bool ptrace_syscall_enter(struct task_struct *task, struct trap_frame *frame)
{
    if (!task || !frame || !task->ptrace_tracer_pid) return false;
    task->ptrace_orig_rax = frame->rax;
    task->ptrace_stop_syscall_entry = false;
    if (!task->ptrace_syscall) return false;
    if (task->ptrace_entry_resume) {
        task->ptrace_entry_resume = false;
        return false;
    }
    task->ptrace_stop_syscall_entry = true;
    frame->rip -= 2;
    if (ptrace_stop(task, LINUX_SIGTRAP, true, 0, LINUX_SI_KERNEL, 0)) return true;
    frame->rip += 2;
    task->ptrace_stop_syscall_entry = false;
    return false;
}

/** @brief Publish the post-syscall stop after the result is in the user frame. */
bool ptrace_syscall_exit(struct task_struct *task)
{
    if (task && task->ptrace_exit_pending) return true;
    if (!task || !task->ptrace_tracer_pid) return false;
    if (task->vfork_child || (task->state == TASK_STOPPED &&
        task->ptrace_event >= LINUX_PTRACE_EVENT_FORK &&
        task->ptrace_event <= LINUX_PTRACE_EVENT_CLONE)) {
        task->ptrace_wait_syscall_exit = true;
        return true;
    }
    if (task->state == TASK_STOPPED) return true;
    if (!task->ptrace_syscall) return false;
    task->ptrace_stop_syscall_entry = false;
    return ptrace_stop(task, LINUX_SIGTRAP, true, 0, LINUX_SI_KERNEL, 0);
}

/** @brief Stop the tracee at a user debug exception and consume single-step.
 * @param task Current task. @param frame Live user registers.
 * @param code Linux SIGTRAP si_code. @return True if the task stopped.
 */
static bool ptrace_exception(struct task_struct *task, struct trap_frame *frame, int code)
{
    if (!task || !frame || !task->ptrace_tracer_pid) return false;
    frame->rflags &= ~(1ULL << 8);
    task->ptrace_single_step = false;
    struct linux_siginfo info = {.signo = LINUX_SIGTRAP, .code = code,
        .fields.fault.address = frame->rip};
    return ptrace_signal_stop(task, &info);
}

/** @brief Stop an attached task at the x86 INT3 instruction. */
bool ptrace_trap(struct task_struct *task, struct trap_frame *frame)
{
    return ptrace_exception(task, frame, LINUX_SI_KERNEL);
}

/** @copydoc ptrace_debug_trap */
bool ptrace_debug_trap(struct task_struct *task, struct trap_frame *frame, uint64_t status)
{
    if (!task) return false;
    task->ptrace_dr6 = status & 0x400fu;
    return ptrace_exception(task, frame,
                            (status & 0xfu) ? LINUX_TRAP_HWBKPT : LINUX_TRAP_TRACE);
}

/** @brief Publish the Linux exec SIGTRAP or PTRACE_EVENT_EXEC stop. */
bool ptrace_exec_event(struct task_struct *task)
{
    if (!task) return false;
    __builtin_memset(task->ptrace_debug_address, 0, sizeof(task->ptrace_debug_address));
    task->ptrace_dr6 = task->ptrace_dr7 = 0;
    if (!task->ptrace_tracer_pid) return false;
    uint32_t event = task->ptrace_options & LINUX_PTRACE_O_TRACEEXEC ?
        LINUX_PTRACE_EVENT_EXEC : 0;
    const struct task_struct *tracer = sched_find(task->ptrace_tracer_pid);
    uint32_t old_tid = task->ptrace_exec_old_tid;
    if (!old_tid && tracer) old_tid = pid_namespace_task_nr(task, tracer->pid_ns);
    task->ptrace_exec_old_tid = 0;
    struct linux_siginfo info = {.signo = LINUX_SIGTRAP, .code = LINUX_SI_USER};
    bool stopped = event ? ptrace_stop(task, LINUX_SIGTRAP, false, event, LINUX_SI_KERNEL, old_tid) :
        ptrace_signal_stop(task, &info);
    if (stopped) {
        task->ptrace_entry_resume = false;
        task->ptrace_stop_syscall_entry = false;
        return true;
    }
    return false;
}

/** @copydoc ptrace_exit_locked */
uint32_t ptrace_exit_locked(struct task_struct *task)
{
    if (!task->ptrace_tracer_pid || task->ptrace_exit_reported ||
        !(task->ptrace_options & LINUX_PTRACE_O_TRACEEXIT)) return 0;
    task->ptrace_exit_reported = true;
    task->ptrace_wait_syscall_exit = false;
    task->ptrace_vfork_done_pid = 0;
    task->ptrace_stop_syscall_entry = false;
    task->ptrace_entry_resume = false;
    ptrace_stop_locked(task, LINUX_SIGTRAP, false, LINUX_PTRACE_EVENT_EXIT,
                       LINUX_SI_KERNEL, (uint32_t)sched_child_exit_info(NULL, task, NULL));
    return task->ptrace_tracer_pid;
}

/** @brief Require a quiescent ptrace stop owned by the calling thread. */
static int ptrace_stopped(struct task_struct *tracer, struct task_struct *tracee)
{
    return tracee->ptrace_tracer_pid == tracer->pid && tracee->ptrace_stopped &&
        tracee->state == TASK_STOPPED && tracee->running_cpu == UINT32_MAX
        ? 0 : -LINUX_ESRCH;
}

/** @brief Preserve or replace the signal approved at a signal-delivery stop.
 * @param tracer Owning tracer. @param tracee Quiescent stopped target.
 * @param signal Native signal number, or zero to suppress delivery.
 * Event and syscall stops ignore the injection argument, as does exiting.
 */
static void ptrace_resume_signal(struct task_struct *tracer, struct task_struct *tracee, uint32_t signal)
{
    if (!tracee->ptrace_signal_stopped || tracee->ptrace_exit_pending) return;
    if (signal && tracee->ptrace_signal_info.signo != (int)signal)
        tracee->ptrace_signal_info = (struct linux_siginfo){
            .signo = (int32_t)signal, .code = LINUX_SI_USER,
            .fields.sender = {.pid = (int32_t)pid_namespace_tgid_nr(tracer, tracee->pid_ns),
                              .uid = tracer->uid},
        };
    tracee->ptrace_signal_ready = signal != 0;
    tracee->ptrace_signal_stopped = false;
}

/** @brief Resume an owned ptrace stop and apply the requested tracing mode. */
static int ptrace_resume(struct task_struct *tracer, struct task_struct *tracee, uint64_t request,
                         uint64_t signal_arg)
{
    int rc = ptrace_stopped(tracer, tracee);
    if (rc) return rc;
    if (signal_arg >= KERNEL_SIGNAL_ACTION_MAX) return -LINUX_EIO;
    ptrace_resume_signal(tracer, tracee, (uint32_t)signal_arg);
    tracee->ptrace_syscall = !tracee->ptrace_exit_pending && request == LINUX_PTRACE_SYSCALL;
    tracee->ptrace_entry_resume = tracee->ptrace_syscall && tracee->ptrace_stop_syscall_entry;
    if (tracee->ptrace_stop_syscall_entry)
        tracee->frame.rax = tracee->ptrace_orig_rax;
    tracee->ptrace_stop_syscall_entry = false;
    tracee->ptrace_single_step = !tracee->ptrace_exit_pending && request == LINUX_PTRACE_SINGLESTEP;
    if (tracee->ptrace_single_step) tracee->frame.rflags |= 1ULL << 8;
    else tracee->frame.rflags &= ~(1ULL << 8);
    tracee->child_event = TASK_CHILD_EVENT_NONE;
    tracee->stop_signal = 0;
    tracee->ptrace_event = 0;
    tracee->ptrace_stop_syscall = false;
    tracee->ptrace_stopped = false;
    uint64_t flags;
    uint32_t tracer_pid = 0;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (tracee->state == TASK_STOPPED && tracee->child_event == TASK_CHILD_EVENT_NONE) {
        if (ptrace_pending_stop_locked(tracee)) tracer_pid = tracee->ptrace_tracer_pid;
        else {
            tracee->wake_tick = 0;
            sched_task_set_state_locked(tracee, tracee->vfork_child || tracee->ptrace_exit_pending
                ? TASK_BLOCKED : TASK_READY);
        }
    }
    sched_request_reschedule_all_online();
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    ptrace_notify_stop(tracer_pid);
    return 0;
}

/** @brief Check the supplied option mask against supported Linux options. */
static bool ptrace_options_valid(uint64_t options)
{
    const uint32_t supported = LINUX_PTRACE_O_TRACESYSGOOD |
        LINUX_PTRACE_O_TRACEEXEC | LINUX_PTRACE_O_TRACEFORK |
        LINUX_PTRACE_O_TRACEVFORK | LINUX_PTRACE_O_TRACECLONE |
        LINUX_PTRACE_O_TRACEVFORKDONE | LINUX_PTRACE_O_TRACEEXIT | LINUX_PTRACE_O_EXITKILL;
    return options <= UINT32_MAX && !((uint32_t)options & ~supported);
}

/** @brief Install a thread-owned trace relationship and its initial options. */
static int ptrace_attach(struct task_struct *tracer, struct task_struct *tracee, bool seize,
                         uint32_t options)
{
    if (sched_task_tgid(tracer) == sched_task_tgid(tracee) || !ptrace_may_access(tracer, tracee))
        return -LINUX_EPERM;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    if (tracee->ptrace_tracer_pid || tracee->state == TASK_EXITED) {
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return tracee->state == TASK_EXITED ? -LINUX_ESRCH : -LINUX_EPERM;
    }
    tracee->ptrace_tracer_pid = tracer->pid;
    tracee->ptrace_seized = seize;
    tracee->ptrace_options = options;
    tracee->ptrace_event = 0;
    tracee->ptrace_trap_code = LINUX_SI_KERNEL;
    tracee->ptrace_stop_syscall = false;
    if (!seize) {
        ptrace_stop_locked(tracee, LINUX_SIGSTOP, false, 0, LINUX_SI_KERNEL, 0);
        tracee->ptrace_signal_stopped = true;
        tracee->ptrace_signal_info = (struct linux_siginfo){
            .signo = LINUX_SIGSTOP, .code = LINUX_SI_KERNEL};
    }
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (!seize) ptrace_notify_stop(tracer->pid);
    return 0;
}

static int ptrace_copy_regs(struct task_struct *tracee, uint64_t address, bool write)
{
    struct linux_user_regs regs;
    if (write) {
        if (user_copy_from_task(sched_current_task(), &regs, address, sizeof(regs)))
            return -LINUX_EFAULT;
        return ptrace_regs_write(tracee, &regs);
    }
    x86_user_regs_export(tracee, &regs);
    return user_copy_to_task(sched_current_task(), address, &regs, sizeof(regs))
        ? -LINUX_EFAULT : 0;
}

/** @brief Identify legacy x86-64 user-area words that Linux permits to change. */
static bool ptrace_user_word_writable(uint64_t offset)
{
    return offset < 16u * sizeof(uint64_t) ||
        offset == __builtin_offsetof(struct linux_user_regs, rip) ||
        offset == __builtin_offsetof(struct linux_user_regs, eflags) ||
        offset == __builtin_offsetof(struct linux_user_regs, rsp) ||
        offset == __builtin_offsetof(struct linux_user_regs, fs_base) ||
        offset == __builtin_offsetof(struct linux_user_regs, gs_base);
}

/** @brief Check one enabled DR7 slot against the requested address and type.
 * @param control The tracee's virtual DR7. @param index DR0 through DR3.
 * @param address Linear address in the user range. @return True if valid.
 */
static bool ptrace_debug_address_valid(uint64_t control, unsigned index, uint64_t address)
{
    if (address >= RELIEFNT_USER_TOP) return false;
    if (!(control & (3u << (2 * index)))) return true;
    unsigned mode = (control >> (16 + 4 * index)) & 15u;
    unsigned type = mode & 3u, encoded_length = mode >> 2;
    const unsigned lengths[] = {1, 2, 8, 4};
    unsigned length = lengths[encoded_length];
    return type != 2 && (type || length == 1) &&
        !(address & (length - 1)) && address <= RELIEFNT_USER_TOP - length;
}

/** @brief Read or update the virtual debug register array in struct user.
 * @param tracer Caller supplying or receiving a word. @param tracee Stopped task.
 * @param index Debug register number. @param value Data or caller output address.
 * @param write True for POKEUSER. @return Zero or negative Linux errno.
 */
static int64_t ptrace_debug_word(struct task_struct *tracer, struct task_struct *tracee, unsigned index,
                                 uint64_t value, bool write)
{
    if (!write) {
        uint64_t word = 0;
        if (index < 4) word = tracee->ptrace_debug_address[index];
        if (index == 6) word = tracee->ptrace_dr6 ^ 0xffff0ff0u;
        if (index == 7) word = tracee->ptrace_dr7;
        return user_copy_to_task(tracer, value, &word, sizeof(word)) ? -LINUX_EFAULT : 0;
    }
    if (index < 4) {
        if (!ptrace_debug_address_valid(tracee->ptrace_dr7, index, value)) return -LINUX_EINVAL;
        tracee->ptrace_debug_address[index] = value;
    } else if (index == 6) {
        tracee->ptrace_dr6 = value ^ 0xffff0ff0u;
    } else if (index == 7) {
        for (unsigned i = 0; i < 4; ++i)
            if (!ptrace_debug_address_valid(value, i, tracee->ptrace_debug_address[i])) return -LINUX_EINVAL;
        if ((value & 0xffu) && arch_user_debug_enable) arch_user_debug_enable();
        tracee->ptrace_dr7 = value;
    } else return -LINUX_EIO;
    return 0;
}

/** @brief Read or update a word in the Linux x86-64 user area. */
static int64_t ptrace_user_word(struct task_struct *tracer, struct task_struct *tracee, uint64_t offset,
                                uint64_t value, bool write)
{
    struct linux_user_regs regs;
    if ((offset & (sizeof(uint64_t) - 1u)) || offset >= X86_USER_SIZE) return -LINUX_EIO;
    if (offset >= X86_USER_DEBUG_OFFSET)
        return ptrace_debug_word(tracer, tracee, (offset - X86_USER_DEBUG_OFFSET) / sizeof(value),
                                  value, write);
    if (offset >= sizeof(regs)) {
        if (write) return -LINUX_EIO;
        const uint64_t zero = 0;
        return user_copy_to_task(tracer, value, &zero, sizeof(zero)) ? -LINUX_EFAULT : 0;
    }
    x86_user_regs_export(tracee, &regs);
    if (write) {
        if (!ptrace_user_word_writable(offset)) return -LINUX_EIO;
        __builtin_memcpy((uint8_t *)&regs + offset, &value, sizeof(value));
        return ptrace_regs_write(tracee, &regs);
    }
    uint64_t word;
    __builtin_memcpy(&word, (const uint8_t *)&regs + offset, sizeof(word));
    return user_copy_to_task(tracer, value, &word, sizeof(word)) ? -LINUX_EFAULT : 0;
}

/** @copydoc x86_user_fpu_export */
void x86_user_fpu_export(struct task_struct *task, uint8_t *image, bool extended)
{
    uint64_t features = arch_fpu_xstate_mask(), present = 0;
    uint8_t *state = sched_task_fpu_state(task);
    uint32_t length = extended ? arch_fpu_state_size() : RELIEFNT_FPU_LEGACY_STATE_SIZE;
    __builtin_memcpy(image, state, length);
    __builtin_memset(image + X86_FXSAVE_RESERVED, 0,
                     X86_XSAVE_HEADER - X86_FXSAVE_RESERVED);
    if (!features) return;

    __builtin_memcpy(&present, state + X86_XSAVE_HEADER, sizeof(present));
    /* XSAVE leaves components in their initial state unwritten. */
    if (!(present & 1u)) {
        const uint16_t control = 0x037f;
        __builtin_memset(image, 0, X86_FXSAVE_MXCSR);
        __builtin_memcpy(image, &control, sizeof(control));
        __builtin_memset(image + 32, 0, X86_FXSAVE_XMM - 32);
    }
    if (!(present & 6u)) {
        const uint32_t mxcsr = 0x1f80, mask = arch_fpu_mxcsr_mask();
        __builtin_memcpy(image + X86_FXSAVE_MXCSR, &mxcsr, sizeof(mxcsr));
        __builtin_memcpy(image + X86_FXSAVE_MXCSR + sizeof(mxcsr), &mask, sizeof(mask));
    }
    if (!(present & 2u))
        __builtin_memset(image + X86_FXSAVE_XMM, 0, X86_FXSAVE_RESERVED - X86_FXSAVE_XMM);
    if (!extended) return;
    if (!(present & 4u)) __builtin_memset(image + X86_XSAVE_YMM, 0, length - X86_XSAVE_YMM);
    __builtin_memcpy(image + X86_XSAVE_FEATURES, &features, sizeof(features));
    __builtin_memset(image + X86_XSAVE_HEADER + sizeof(present), 0,
                     X86_XSAVE_YMM - X86_XSAVE_HEADER - sizeof(present));
}

/** @brief Transfer the stopped task's FPU state without committing invalid input.
 * @param tracer Calling task supplying or receiving bytes. @param tracee Stopped task.
 * @param data User buffer address. @param length Regset length in bytes.
 * @param extended True for standard XSAVE. @param write True to replace state.
 * @return Zero or a negative Linux errno.
 */
static int ptrace_fpu(struct task_struct *tracer, struct task_struct *tracee, uint64_t data,
                       uint64_t length, bool extended, bool write)
{
    uint8_t image[RELIEFNT_FPU_STATE_MAX_SIZE];
    uint64_t features = arch_fpu_xstate_mask(), present = 0;
    uint32_t size = extended ? arch_fpu_state_size() : RELIEFNT_FPU_LEGACY_STATE_SIZE;
    if (extended && !features) return -LINUX_ENODEV;
    if (!write) {
        x86_user_fpu_export(tracee, image, extended);
        return user_copy_to_task(tracer, data, image, length) ? -LINUX_EFAULT : 0;
    }
    if (length != size) return extended ? -LINUX_EFAULT : -LINUX_EINVAL;
    if (user_copy_from_task(tracer, image, data, length)) return -LINUX_EFAULT;
    uint32_t mxcsr;
    __builtin_memcpy(&mxcsr, image + X86_FXSAVE_MXCSR, sizeof(mxcsr));
    if (mxcsr & ~arch_fpu_mxcsr_mask()) return -LINUX_EINVAL;
    uint8_t *state = sched_task_fpu_state(tracee);
    if (extended) {
        __builtin_memcpy(&present, image + X86_XSAVE_HEADER, sizeof(present));
        if (present & ~features) return -LINUX_EINVAL;
        for (unsigned i = X86_XSAVE_HEADER + sizeof(present); i < X86_XSAVE_YMM; ++i)
            if (image[i]) return -LINUX_EINVAL;
    } else if (features) {
        __builtin_memcpy(&present, state + X86_XSAVE_HEADER, sizeof(present));
        present |= 3u;
        __builtin_memcpy(state + X86_XSAVE_HEADER, &present, sizeof(present));
    }
    __builtin_memset(image + X86_FXSAVE_RESERVED, 0,
                     X86_XSAVE_HEADER - X86_FXSAVE_RESERVED);
    __builtin_memcpy(state, image, size);
    return 0;
}

/** @brief Apply ptrace's native register set selection and versioned iovec.
 * @param tracee Stopped task. @param type ELF note type.
 * @param data Caller iovec address. @param write True to update the tracee.
 * @return Zero or the Linux errno for the regset or user copy.
 */
static int64_t ptrace_regset(struct task_struct *tracee, uint64_t type, uint64_t data, bool write)
{
    struct task_struct *caller = sched_current_task();
    struct ptrace_iovec iov;
    if (user_copy_from_task(caller, &iov, data, sizeof(iov))) return -LINUX_EFAULT;
    if (iov.length % sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t size;
    switch (type) {
    case LINUX_NT_PRSTATUS: size = sizeof(struct linux_user_regs); break;
    case LINUX_NT_PRFPREG: size = RELIEFNT_FPU_LEGACY_STATE_SIZE; break;
    case LINUX_NT_X86_XSTATE: size = arch_fpu_state_size(); break;
    default: return -LINUX_EINVAL;
    }
    if (iov.length > size) iov.length = size;
    if (type != LINUX_NT_PRSTATUS) {
        int rc = ptrace_fpu(caller, tracee, iov.base, iov.length, type == LINUX_NT_X86_XSTATE, write);
        if (rc) return rc;
        return user_copy_to_task(caller, data, &iov, sizeof(iov)) ? -LINUX_EFAULT : 0;
    }
    struct linux_user_regs regs;
    x86_user_regs_export(tracee, &regs);
    if (write) {
        if (user_copy_from_task(caller, &regs, iov.base, iov.length)) return -LINUX_EFAULT;
        int rc=ptrace_regs_write(tracee, &regs);
        if (rc) return rc;
    } else {
        if (user_copy_to_task(caller, iov.base, &regs, iov.length)) return -LINUX_EFAULT;
    }
    return user_copy_to_task(caller, data, &iov, sizeof(iov)) ? -LINUX_EFAULT : 0;
}

/** @brief Implement native debugger requests with Landlock tracer ancestry.
 * @param tracer Calling thread. @param request Linux ptrace request.
 * @param pid Target PID. @param address Request-specific address.
 * @param data Request-specific data or user pointer.
 * @return Zero, request data, or negative errno. TRACEME checks the parent domain. */
int64_t syscall_ptrace(struct task_struct *tracer, uint64_t request, uint64_t pid,
                       uint64_t address, uint64_t data)
{
    if (request == LINUX_PTRACE_TRACEME) {
        if (!tracer || tracer->ptrace_tracer_pid) return -LINUX_EPERM;
        struct task_struct *parent = sched_find(tracer->pdeath_parent_pid);
        if (!parent || !parent->pid || !landlock_ptrace_allowed(parent, tracer))
            return -LINUX_EPERM;
        if (parent->state != TASK_EXITED) tracer->ptrace_tracer_pid = parent->pid;
        return 0;
    }
    if (!tracer || !pid || pid > INT32_MAX) return -LINUX_ESRCH;
    struct task_struct *tracee=pid_namespace_find_task(tracer->pid_ns, (uint32_t)pid, true);
    if (!tracee || tracee->kind != TASK_KIND_USER || tracee->state == TASK_EXITED)
        return -LINUX_ESRCH;
    if (request == LINUX_PTRACE_ATTACH || request == LINUX_PTRACE_SEIZE) {
        bool seize = request == LINUX_PTRACE_SEIZE;
        if (seize && (address || !ptrace_options_valid(data))) return -LINUX_EIO;
        return ptrace_attach(tracer, tracee, seize, seize ? (uint32_t)data : 0);
    }
    if (request == LINUX_PTRACE_INTERRUPT) {
        if (tracee->ptrace_tracer_pid != tracer->pid) return -LINUX_ESRCH;
        if (!tracee->ptrace_seized) return -LINUX_EIO;
        if (tracee->state == TASK_STOPPED) return -LINUX_EIO;
        return ptrace_stop(tracee, LINUX_SIGTRAP, false, LINUX_PTRACE_EVENT_STOP, LINUX_SI_KERNEL, 0) ?
            0 : -LINUX_ESRCH;
    }
    if (request == LINUX_PTRACE_DETACH) {
        int rc=ptrace_stopped(tracer,tracee);
        if (rc) return rc;
        if (data >= KERNEL_SIGNAL_ACTION_MAX) return -LINUX_EIO;
        ptrace_resume_signal(tracer, tracee, (uint32_t)data);
        uint64_t flags;
        raw_spin_lock_irqsave(&scheduler_lock, flags);
        sched_ptrace_unlink_locked(tracee);
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        return 0;
    }
    if (request == LINUX_PTRACE_CONT || request == LINUX_PTRACE_SYSCALL ||
        request == LINUX_PTRACE_SINGLESTEP)
        return ptrace_resume(tracer,tracee,request,data);
    int rc=ptrace_stopped(tracer,tracee);
    if (rc) return rc;
    switch (request) {
    case LINUX_PTRACE_PEEKTEXT: case LINUX_PTRACE_PEEKDATA: {
        uint64_t word;
        if (user_copy_from_task(tracee,&word,address,sizeof(word))) return -LINUX_EIO;
        return user_copy_to_task(tracer, data, &word, sizeof(word)) ? -LINUX_EFAULT : 0;
    }
    case LINUX_PTRACE_POKETEXT: case LINUX_PTRACE_POKEDATA:
        return user_ptrace_write_task(tracee,address,&data,sizeof(data)) ? -LINUX_EIO : 0;
    case LINUX_PTRACE_PEEKUSER:
        return ptrace_user_word(tracer, tracee, address, data, false);
    case LINUX_PTRACE_POKEUSER:
        return ptrace_user_word(tracer, tracee, address, data, true);
    case LINUX_PTRACE_GETREGS: return ptrace_copy_regs(tracee,data,false);
    case LINUX_PTRACE_SETREGS: return ptrace_copy_regs(tracee,data,true);
    case LINUX_PTRACE_GETFPREGS: case LINUX_PTRACE_SETFPREGS:
        return ptrace_fpu(tracer, tracee, data, RELIEFNT_FPU_LEGACY_STATE_SIZE,
                           false, request == LINUX_PTRACE_SETFPREGS);
    case LINUX_PTRACE_GETREGSET: return ptrace_regset(tracee,address,data,false);
    case LINUX_PTRACE_SETREGSET: return ptrace_regset(tracee,address,data,true);
    case LINUX_PTRACE_SETOPTIONS: {
        if (!ptrace_options_valid(data)) return -LINUX_EINVAL;
        tracee->ptrace_options=(uint32_t)data;
        return 0;
    }
    case LINUX_PTRACE_GETEVENTMSG:
        return user_copy_to_task(tracer,data,&tracee->ptrace_event_message,
                                 sizeof(tracee->ptrace_event_message)) ? -LINUX_EFAULT : 0;
    case LINUX_PTRACE_GETSIGINFO: {
        struct linux_siginfo info={.signo=(int32_t)(tracee->stop_signal & 0x7fu),
                                   .code=tracee->ptrace_trap_code};
        if (tracee->ptrace_signal_stopped) info = tracee->ptrace_signal_info;
        else if (tracee->ptrace_event)
            info.code = (int32_t)((tracee->ptrace_event << 8) | LINUX_SIGTRAP);
        else if (info.code == LINUX_TRAP_HWBKPT || info.code == LINUX_TRAP_TRACE)
            info.fields.fault.address = tracee->frame.rip;
        return user_copy_to_task(tracer,data,&info,sizeof(info)) ? -LINUX_EFAULT : 0;
    }
    case LINUX_PTRACE_KILL:
        return sched_signal_user_task(tracee->pid, LINUX_SIGKILL) ? -LINUX_ESRCH : 0;
    case LINUX_PTRACE_LISTEN:
        return -LINUX_EIO;
    default: return -LINUX_EIO;
    }
}
