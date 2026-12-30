/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_FIND_H
#define _LINUX_FIND_H
#include <linux/bitops.h>

/** @brief Find the first set bit in [offset, size), or size if none is set. */
static inline unsigned long find_next_bit(const unsigned long *addr, unsigned long size,
                                          unsigned long offset)
{
    if (offset >= size) return size;
    unsigned long i = BIT_WORD(offset);
    unsigned long word = addr[i] & (~0UL << (offset % BITS_PER_LONG));
    while (!word) {
        if (++i >= BITS_TO_LONGS(size)) return size;
        word = addr[i];
    }
    unsigned long bit = i * BITS_PER_LONG + __ffs(word);
    return bit < size ? bit : size;
}

static inline unsigned long find_first_bit(const unsigned long *addr, unsigned long size)
{
    return find_next_bit(addr, size, 0);
}

static inline unsigned long find_next_zero_bit(const unsigned long *addr, unsigned long size,
                                          unsigned long offset)
{
    if (offset >= size) return size;
    unsigned long i = BIT_WORD(offset);
    unsigned long word = ~addr[i] & (~0UL << (offset % BITS_PER_LONG));
    while (!word) {
        if (++i >= BITS_TO_LONGS(size)) return size;
        word = ~addr[i];
    }
    unsigned long bit = i * BITS_PER_LONG + __ffs(word);
    return bit < size ? bit : size;
}

static inline unsigned long find_first_zero_bit(const unsigned long *addr, unsigned long size)
{
    return find_next_zero_bit(addr, size, 0);
}

#define for_each_clear_bit(bit, addr, size) \
    for ((bit) = find_first_zero_bit((addr), (size)); (bit) < (size); \
         (bit) = find_next_zero_bit((addr), (size), (bit) + 1))

#define for_each_set_bit(bit, addr, size) \
    for ((bit) = find_first_bit((addr), (size)); (bit) < (size); \
         (bit) = find_next_bit((addr), (size), (bit) + 1))
#endif
