/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ATOMIC_H
#define RELIEFNT_LINUX_ATOMIC_H
#include <linux/types.h>

typedef struct { long counter; } atomic_long_t;
#define ATOMIC_LONG_INIT(n) { .counter = (n) }
static inline long atomic_long_read(const atomic_long_t *v)
{
    return __atomic_load_n(&v->counter, __ATOMIC_RELAXED);
}
static inline void atomic_long_set(atomic_long_t *v, long n)
{
    __atomic_store_n(&v->counter, n, __ATOMIC_RELAXED);
}
static inline long atomic_long_add_return(long n, atomic_long_t *v)
{
    return __atomic_add_fetch(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline long atomic_long_sub_return(long n, atomic_long_t *v)
{
    return __atomic_sub_fetch(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline long atomic_long_inc_return(atomic_long_t *v) { return atomic_long_add_return(1, v); }
static inline long atomic_long_dec_return(atomic_long_t *v) { return atomic_long_sub_return(1, v); }
static inline void atomic_long_inc(atomic_long_t *v) { (void)atomic_long_inc_return(v); }
static inline void atomic_long_dec(atomic_long_t *v) { (void)atomic_long_dec_return(v); }
static inline bool atomic_long_dec_and_test(atomic_long_t *v) { return !atomic_long_dec_return(v); }

typedef struct { int counter; } atomic_t;
#define ATOMIC_INIT(n) { .counter = (n) }
static inline void atomic_or(int mask, atomic_t *v)
{
    __atomic_fetch_or(&v->counter, mask, __ATOMIC_RELAXED);
}
static inline void atomic_and(int mask, atomic_t *v)
{
    __atomic_fetch_and(&v->counter, mask, __ATOMIC_RELAXED);
}
static inline void atomic_andnot(int mask, atomic_t *v)
{
    atomic_and(~mask, v);
}
static inline int atomic_read(const atomic_t *v)
{
    return __atomic_load_n(&v->counter, __ATOMIC_RELAXED);
}
static inline void atomic_set_release(atomic_t *v, int n)
{
    __atomic_store_n(&v->counter, n, __ATOMIC_RELEASE);
}
static inline int atomic_read_acquire(const atomic_t *v)
{
    return __atomic_load_n(&v->counter, __ATOMIC_ACQUIRE);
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
typedef struct { s64 counter; } atomic64_t;
#define ATOMIC64_INIT(n) { .counter = (n) }
static inline s64 atomic64_read(const atomic64_t *v)
{
    return __atomic_load_n(&v->counter, __ATOMIC_RELAXED);
}
static inline s64 atomic64_read_acquire(const atomic64_t *v)
{
    return __atomic_load_n(&v->counter, __ATOMIC_ACQUIRE);
}
static inline void atomic64_set(atomic64_t *v, s64 n)
{
    __atomic_store_n(&v->counter, n, __ATOMIC_RELAXED);
}
static inline void atomic64_set_release(atomic64_t *v, s64 n)
{
    __atomic_store_n(&v->counter, n, __ATOMIC_RELEASE);
}
static inline s64 atomic64_cmpxchg(atomic64_t *v, s64 old, s64 value)
{
    __atomic_compare_exchange_n(&v->counter, &old, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return old;
}
static inline s64 atomic64_xchg(atomic64_t *v, s64 n)
{
    return __atomic_exchange_n(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline s64 atomic64_add_return(s64 n, atomic64_t *v)
{
    return __atomic_add_fetch(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline s64 atomic64_sub_return(s64 n, atomic64_t *v)
{
    return __atomic_sub_fetch(&v->counter, n, __ATOMIC_SEQ_CST);
}
static inline void atomic64_add(s64 n, atomic64_t *v) { __atomic_fetch_add(&v->counter, n, __ATOMIC_RELAXED); }
static inline void atomic64_sub(s64 n, atomic64_t *v) { __atomic_fetch_sub(&v->counter, n, __ATOMIC_RELAXED); }
static inline void atomic64_inc(atomic64_t *v) { atomic64_add(1, v); }
static inline void atomic64_dec(atomic64_t *v) { atomic64_sub(1, v); }
static inline s64 atomic64_inc_return(atomic64_t *v) { return atomic64_add_return(1, v); }
static inline s64 atomic64_dec_return(atomic64_t *v) { return atomic64_sub_return(1, v); }
static inline bool atomic64_dec_and_test(atomic64_t *v) { return !atomic64_dec_return(v); }
#endif
