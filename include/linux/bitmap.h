/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_BITMAP_H
#define _LINUX_BITMAP_H
#include <linux/find.h>
#include <linux/string.h>

int bitmap_parse(const char *buf, unsigned int buflen, unsigned long *dst, int nbits);
int bitmap_parse_user(const char __user *buf, unsigned int len, unsigned long *dst, int nbits);
int bitmap_parselist(const char *buf, unsigned long *dst, int nbits);
int bitmap_parselist_user(const char __user *buf, unsigned int len, unsigned long *dst, int nbits);

unsigned long *bitmap_alloc(unsigned int nbits, gfp_t flags);
unsigned long *bitmap_zalloc(unsigned int nbits, gfp_t flags);
void bitmap_free(const unsigned long *bits);
void bitmap_set(unsigned long *map, unsigned int start, int len);
void bitmap_clear(unsigned long *map, unsigned int start, int len);
void bitmap_or(unsigned long *dst, const unsigned long *a, const unsigned long *b, unsigned int bits);
bool bitmap_and(unsigned long *dst, const unsigned long *a, const unsigned long *b, unsigned int bits);
bool bitmap_andnot(unsigned long *dst, const unsigned long *a, const unsigned long *b, unsigned int bits);
unsigned long bitmap_find_next_zero_area_off(unsigned long *map, unsigned long size,
                                             unsigned long start, unsigned int nr,
                                             unsigned long align_mask, unsigned long align_offset);
static inline unsigned long bitmap_find_next_zero_area(unsigned long *map, unsigned long size,
                                                       unsigned long start, unsigned int nr,
                                                       unsigned long align_mask)
{
    return bitmap_find_next_zero_area_off(map, size, start, nr, align_mask, 0);
}

#define DECLARE_BITMAP(name, bits) unsigned long name[BITS_TO_LONGS(bits)]
#define BITMAP_LAST_WORD_MASK(bits) (~0UL >> (-(bits) & (BITS_PER_LONG - 1)))

static inline void bitmap_zero(unsigned long *dst, unsigned int bits)
{
    memset(dst, 0, BITS_TO_LONGS(bits) * sizeof(*dst));
}

static inline void bitmap_fill(unsigned long *dst, unsigned int bits)
{
    memset(dst, 0xff, BITS_TO_LONGS(bits) * sizeof(*dst));
}

static inline void bitmap_copy(unsigned long *dst, const unsigned long *src, unsigned int bits)
{
    memcpy(dst, src, BITS_TO_LONGS(bits) * sizeof(*dst));
}

static inline bool bitmap_empty(const unsigned long *src, unsigned int bits)
{
    return find_first_bit(src, bits) == bits;
}

static inline bool bitmap_subset(const unsigned long *a, const unsigned long *b, unsigned int bits)
{
    unsigned int full = bits / BITS_PER_LONG;
    for (unsigned int i = 0; i < full; ++i)
        if (a[i] & ~b[i]) return false;
    return !(bits % BITS_PER_LONG) || !(a[full] & ~b[full] & BITMAP_LAST_WORD_MASK(bits));
}

static inline unsigned int bitmap_weight(const unsigned long *src, unsigned int bits)
{
    unsigned int sum = 0, bit;
    for_each_set_bit(bit, src, bits) ++sum;
    return sum;
}
#endif
