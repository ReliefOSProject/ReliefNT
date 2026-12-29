/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_COMPLETION_H
#define RELIEFNT_COMPLETION_H
#include <linux/completion.h>

/** @brief Wait outside locks, suspending a depth-one execution transaction.
 * @param x Caller-retained completion. @param timeout Relative ticks, LONG_MAX
 * for no deadline. Returns positive remaining time (at least one on success),
 * zero on expiry, or a negative context error for native callers.
 */
long kernel_wait_for_completion(struct completion *x, unsigned long timeout);
#endif
