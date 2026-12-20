/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_RANDOM_H
#define RELIEFNT_RANDOM_H

#include <reliefnt/types.h>

/** @brief Attempt early seeding, after the kernel heap is available. */
void kernel_random_init(void);
/** @brief Start the periodic reseed worker once kernel tasks are available. */
void kernel_random_start_worker(void);
/** @brief Test whether a trusted source has seeded the generator.
 * @return True after trusted seeding has been published, including to modules.
 */
bool kernel_random_ready(void);
/** @brief Mix caller-supplied bytes without crediting them as entropy. */
void kernel_random_mix(const void *buffer, size_t length);
/** @brief Wait interruptibly for trusted seeding, or return EAGAIN.
 * @return Zero, negative errno, or the syscall parking sentinel.
 */
int kernel_random_wait(bool nonblocking);
/** @brief Fill a kernel buffer, allowing uncredited output before seeding.
 * Callers requiring seeded output first check kernel_random_ready or wait with
 * kernel_random_wait. This task/IRQ-safe operation never waits for entropy.
 * @param buffer Writable kernel memory, required when length is nonzero.
 * @param length Number of bytes to fill.
 * @return Zero on success, or EFAULT for a NULL nonempty buffer.
 */
int kernel_random_fill(void *buffer, size_t length);

#endif
