/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/rational.h>

/** @copydoc rational_best_approximation */
void rational_best_approximation(unsigned long numerator, unsigned long denominator,
        unsigned long max_num, unsigned long max_den, unsigned long *best_num, unsigned long *best_den)
{
    unsigned long p = 1, q = 0, previous_p = 0, previous_q = 1;
    while (denominator && max_den) {
        unsigned long step = numerator / denominator;
        unsigned long fit = step;
        if (p && (max_num - previous_p) / p < fit) fit = (max_num - previous_p) / p;
        if (q && (max_den - previous_q) / q < fit) fit = (max_den - previous_q) / q;
        unsigned long next_p = previous_p + p * fit;
        unsigned long next_q = previous_q + q * fit;
        if (fit != step) {
            /* Compare the last convergent with the bounded intermediate
             * fraction. Cancel their common determinant before multiplying. */
            unsigned long remainder = numerator - denominator * fit;
            if (!q || (__uint128_t)remainder * q < (__uint128_t)denominator * next_q) {
                p = next_p;
                q = next_q;
            }
            break;
        }
        previous_p = p;
        previous_q = q;
        p = next_p;
        q = next_q;
        unsigned long remainder = numerator % denominator;
        numerator = denominator;
        denominator = remainder;
    }
    *best_num = p;
    *best_den = q;
}
EXPORT_SYMBOL(rational_best_approximation);
