/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RATIONAL_H
#define _LINUX_RATIONAL_H
/** @brief Select the closest ratio that fits two hardware bit fields. */
void rational_best_approximation(unsigned long numerator, unsigned long denominator,
        unsigned long max_num, unsigned long max_den, unsigned long *best_num, unsigned long *best_den);
#endif
