/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/syscall_internal.h>
#include <reliefnt/syscall.h>
#include <reliefnt/landlock.h>
#include <reliefnt/sched.h>

/** @brief Claim the three native Linux Landlock operations.
 * @param number Native syscall number. @param a1 Unused second argument.
 * @return True for a Landlock syscall, including disabled configurations.
 */
int syscall_security_owns(uint64_t number, uint64_t a1)
{
    (void)a1;
    return number == __NR_landlock_create_ruleset || number == __NR_landlock_add_rule ||
        number == __NR_landlock_restrict_self;
}

/** @brief Route native Landlock calls to the current thread's security state.
 * @param number Native syscall number. @param a0 First syscall argument.
 * @param a1 Second syscall argument. @param a2 Third syscall argument.
 * @param a3 Fourth syscall argument. @param a4 Unused fifth argument.
 * @param a5 Unused sixth argument.
 * @return Landlock result, negative Linux errno or usercopy retry.
 */
int64_t syscall_security_dispatch(uint64_t number, uint64_t a0, uint64_t a1,
    uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    return landlock_syscall(sched_current_task(), number, a0, a1, a2, a3);
}
