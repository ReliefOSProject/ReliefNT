/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_REFCOUNT_H
#define RELIEFNT_LINUX_REFCOUNT_H
#include <linux/atomic.h>

typedef struct { atomic_t refs; } refcount_t;
#define REFCOUNT_INIT(n) { .refs = ATOMIC_INIT(n) }
#define REFCOUNT_MAX INT32_MAX
#define REFCOUNT_SATURATED (INT32_MIN / 2)

static inline void refcount_set(refcount_t *r, int n) { atomic_set(&r->refs, n); }
static inline unsigned int refcount_read(const refcount_t *r) { return atomic_read(&r->refs); }

/* A saturated object leaks rather than wrapping to a premature final put.
 * Increments depend on an existing lifetime guarantee, so they need no fence. */
static inline bool refcount_add_not_zero(int n, refcount_t *r)
{
    int old = atomic_read(&r->refs);
    while (old) {
        if (old < 0)
            return true;
        int next = n < 0 || n > REFCOUNT_MAX - old ? REFCOUNT_SATURATED : old + n;
        if (__atomic_compare_exchange_n(&r->refs.counter, &old, next, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}
static inline bool refcount_inc_not_zero(refcount_t *r) { return refcount_add_not_zero(1, r); }
static inline void refcount_add(int n, refcount_t *r)
{
    if (!refcount_add_not_zero(n, r))
        refcount_set(r, REFCOUNT_SATURATED);
}
static inline void refcount_inc(refcount_t *r) { refcount_add(1, r); }

static inline bool refcount_sub_and_test(int n, refcount_t *r)
{
    int old = atomic_read(&r->refs);
    for (;;) {
        if (old < 0)
            return false;
        int next = n <= 0 || n > old ? REFCOUNT_SATURATED : old - n;
        if (__atomic_compare_exchange_n(&r->refs.counter, &old, next, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            if (!next)
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
            return !next;
        }
    }
}
static inline bool refcount_dec_and_test(refcount_t *r) { return refcount_sub_and_test(1, r); }
static inline void refcount_dec(refcount_t *r)
{
    if (refcount_dec_and_test(r))
        refcount_set(r, REFCOUNT_SATURATED);
}
#endif
