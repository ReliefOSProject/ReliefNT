/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_BITOPS_H
#define _LINUX_BITOPS_H
#include <linux/bits.h>
#include <linux/types.h>

#define BITS_TO_LONGS(nr) (((nr) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define BITS_TO_U64(nr) (((nr) + 63) / 64)
#define BITS_TO_U32(nr) (((nr) + 31) / 32)
#define BITS_TO_BYTES(nr) (((nr) + 7) / 8)

static inline bool test_bit(unsigned long nr, const volatile unsigned long *addr)
{
    return (__atomic_load_n(addr + BIT_WORD(nr), __ATOMIC_RELAXED) & BIT_MASK(nr)) != 0;
}

static inline bool test_bit_acquire(unsigned long nr, const volatile unsigned long *addr)
{
    return (__atomic_load_n(addr + BIT_WORD(nr), __ATOMIC_ACQUIRE) & BIT_MASK(nr)) != 0;
}

static inline void set_bit(unsigned long nr, volatile unsigned long *addr)
{
    __atomic_fetch_or(addr + BIT_WORD(nr), BIT_MASK(nr), __ATOMIC_RELAXED);
}

static inline bool test_and_set_bit(unsigned long nr, volatile unsigned long *addr)
{
    unsigned long old = __atomic_fetch_or(addr + BIT_WORD(nr), BIT_MASK(nr), __ATOMIC_SEQ_CST);
    return (old & BIT_MASK(nr)) != 0;
}

static inline void __set_bit(unsigned long nr, volatile unsigned long *addr)
{
    addr[BIT_WORD(nr)] |= BIT_MASK(nr);
}

static inline bool __test_and_set_bit(unsigned long nr, volatile unsigned long *addr)
{
    bool was_set = test_bit(nr, addr);
    __set_bit(nr, addr);
    return was_set;
}

static inline void clear_bit(unsigned long nr, volatile unsigned long *addr)
{
    __atomic_fetch_and(addr + BIT_WORD(nr), ~BIT_MASK(nr), __ATOMIC_RELAXED);
}

static inline bool test_and_clear_bit(unsigned long nr, volatile unsigned long *addr)
{
    unsigned long old = __atomic_fetch_and(addr + BIT_WORD(nr), ~BIT_MASK(nr), __ATOMIC_SEQ_CST);
    return (old & BIT_MASK(nr)) != 0;
}

static inline void __clear_bit(unsigned long nr, volatile unsigned long *addr)
{
    addr[BIT_WORD(nr)] &= ~BIT_MASK(nr);
}

static inline bool __test_and_clear_bit(unsigned long nr, volatile unsigned long *addr)
{
    bool was_set = test_bit(nr, addr);
    __clear_bit(nr, addr);
    return was_set;
}

static inline void change_bit(unsigned long nr, volatile unsigned long *addr)
{
    __atomic_fetch_xor(addr + BIT_WORD(nr), BIT_MASK(nr), __ATOMIC_RELAXED);
}

static inline bool test_and_change_bit(unsigned long nr, volatile unsigned long *addr)
{
    unsigned long old = __atomic_fetch_xor(addr + BIT_WORD(nr), BIT_MASK(nr), __ATOMIC_SEQ_CST);
    return (old & BIT_MASK(nr)) != 0;
}

static inline void __change_bit(unsigned long nr, volatile unsigned long *addr)
{
    addr[BIT_WORD(nr)] ^= BIT_MASK(nr);
}

static inline bool __test_and_change_bit(unsigned long nr, volatile unsigned long *addr)
{
    bool was_set = test_bit(nr, addr);
    __change_bit(nr, addr);
    return was_set;
}

static inline void assign_bit(unsigned long nr, volatile unsigned long *addr, bool value)
{
    if (value) set_bit(nr, addr);
    else clear_bit(nr, addr);
}

static inline void clear_bit_unlock(unsigned long nr, volatile unsigned long *addr)
{
    __atomic_fetch_and(addr + BIT_WORD(nr), ~BIT_MASK(nr), __ATOMIC_RELEASE);
}

static inline bool test_and_set_bit_lock(unsigned long nr, volatile unsigned long *addr)
{
    return (__atomic_fetch_or(addr + BIT_WORD(nr), BIT_MASK(nr), __ATOMIC_ACQUIRE) & BIT_MASK(nr)) != 0;
}

static inline unsigned int hweight8(unsigned int word) { return __builtin_popcount(word & 0xffu); }
static inline unsigned int hweight16(unsigned int word) { return __builtin_popcount(word & 0xffffu); }
static inline unsigned int hweight32(unsigned int word) { return __builtin_popcount(word); }
static inline unsigned int hweight64(u64 word) { return __builtin_popcountll(word); }
static inline unsigned long hweight_long(unsigned long word) { return __builtin_popcountl(word); }
static inline unsigned long __ffs(unsigned long word) { return __builtin_ctzl(word); }
static inline unsigned long __fls(unsigned long word) { return BITS_PER_LONG - 1 - __builtin_clzl(word); }
static inline int fls(unsigned int x) { return x ? 32 - __builtin_clz(x) : 0; }
static inline int fls64(u64 x) { return x ? 64 - __builtin_clzll(x) : 0; }
static inline unsigned int fls_long(unsigned long x) { return x ? __fls(x) + 1 : 0; }
#endif
