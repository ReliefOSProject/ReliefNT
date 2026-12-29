/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ATOMIC_H
#define RELIEFNT_LINUX_ATOMIC_H
#include <reliefnt/types.h>

typedef struct { int counter; } atomic_t;
#define ATOMIC_INIT(n) { .counter = (n) }
static inline int atomic_read(const atomic_t *v)
{
    return __atomic_load_n(&v->counter, __ATOMIC_RELAXED);
}
static inline void atomic_set(atomic_t *v, int n)
{
    __atomic_store_n(&v->counter, n, __ATOMIC_RELAXED);
}
static inline int atomic_cmpxchg(atomic_t *v, int old, int new_value)
{
    __atomic_compare_exchange_n(&v->counter, &old, new_value, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
    return old;
}
static inline int atomic_xchg(atomic_t *v, int n)
{
    return __atomic_exchange_n(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline void atomic_add(int n, atomic_t *v) { __atomic_fetch_add(&v->counter, n, __ATOMIC_RELAXED); }
static inline void atomic_sub(int n, atomic_t *v) { __atomic_fetch_sub(&v->counter, n, __ATOMIC_RELAXED); }
static inline void atomic_inc(atomic_t *v) { atomic_add(1, v); }
static inline void atomic_dec(atomic_t *v) { atomic_sub(1, v); }
static inline int atomic_add_return(int n, atomic_t *v)
{
    return __atomic_add_fetch(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline int atomic_sub_return(int n, atomic_t *v)
{
    return __atomic_sub_fetch(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline int atomic_inc_return(atomic_t *v) { return atomic_add_return(1, v); }
static inline int atomic_dec_return(atomic_t *v) { return atomic_sub_return(1, v); }
static inline bool atomic_dec_and_test(atomic_t *v) { return !atomic_dec_return(v); }
static inline bool atomic_inc_and_test(atomic_t *v) { return !atomic_inc_return(v); }
#endif
