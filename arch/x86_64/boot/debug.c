/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/arch.h>
#include <reliefnt/sched.h>

/* The assembly fast path remains inactive until a tracee enables DR7. */
bool arch_user_debug_enabled;

/** @copydoc arch_user_debug_enable */
void arch_user_debug_enable(void)
{
    __atomic_store_n(&arch_user_debug_enabled, true, __ATOMIC_RELEASE);
}

/** @copydoc arch_user_debug_status */
uint64_t arch_user_debug_status(void)
{
    uint64_t status;
    __asm__ volatile("mov %%dr6,%0; mov %1,%%dr6" : "=&r"(status)
                     : "r"(UINT64_C(0xffff0ff0)) : "memory");
    return status;
}

/** @copydoc arch_user_debug_restore
 * Interrupts are disabled. Entry assembly disarmed DR7 before kernel access
 * to user memory, and the task still owns the outgoing CPU reservation.
 */
void arch_user_debug_restore(void)
{
    const struct task_struct *task = sched_current_task();
    if (!task || !(task->ptrace_dr7 & 0xff)) return;
    uint64_t control = (task->ptrace_dr7 & 0xffff03ffu) | 0x400u;
    __asm__ volatile("mov %0,%%dr0; mov %1,%%dr1; mov %2,%%dr2; mov %3,%%dr3; "
                     "mov %4,%%dr6; mov %5,%%dr7"
                     : : "r"(task->ptrace_debug_address[0]), "r"(task->ptrace_debug_address[1]),
                         "r"(task->ptrace_debug_address[2]), "r"(task->ptrace_debug_address[3]),
                         "r"(UINT64_C(0xffff0ff0)), "r"(control) : "memory");
}
