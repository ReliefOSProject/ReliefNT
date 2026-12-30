/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_COREDUMP_H
#define RELIEFNT_COREDUMP_H

#include <reliefnt/types.h>

struct linux_siginfo;
struct task_struct;
struct trap_frame;

/** @brief Leave a dumpable fatal signal pending for user-frame delivery.
 * @param task Signal recipient under execution ownership.
 * @return True when the recipient was made eligible for the delivery boundary.
 */
bool coredump_defer_signal(struct task_struct *task) __attribute__((weak));

/** @brief Start an ELF dump before the fatal signal retires the thread group.
 * @param task Faulting current task under execution ownership.
 * @param frame Its final live user registers, or NULL without an available context.
 * @param info Signal and fault metadata from the native delivery queue.
 */
void coredump_start(struct task_struct *task, const struct trap_frame *frame,
                    const struct linux_siginfo *info) __attribute__((weak));

/** @brief Preserve a retiring sibling's live register state for the dump.
 * @param task Retiring task that still owns this CPU's user registers.
 * @param frame Its live user frame, nullable for an ordinary scheduler retry.
 * Caller holds execution ownership and will retire the reservation afterward.
 */
void coredump_capture(struct task_struct *task, const struct trap_frame *frame) __attribute__((weak));

/** @brief Advance a bounded ELF dump step before releasing process resources.
 * @param task Exited, quiescent task under execution ownership.
 * @return True when the caller can release the task's memory and files.
 */
bool coredump_release_ready(struct task_struct *task) __attribute__((weak));

#endif
