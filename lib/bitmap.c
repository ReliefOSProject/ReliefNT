/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/bitmap.h>
#include <linux/export.h>
#include <linux/slab.h>

unsigned long *bitmap_alloc(unsigned int nbits, gfp_t flags)
{
    return kmalloc_array(BITS_TO_LONGS((unsigned long)nbits), sizeof(unsigned long), flags);
}
EXPORT_SYMBOL(bitmap_alloc);

unsigned long *bitmap_zalloc(unsigned int nbits, gfp_t flags)
{
    return bitmap_alloc(nbits, flags | __GFP_ZERO);
}
EXPORT_SYMBOL(bitmap_zalloc);

void bitmap_free(const unsigned long *bits)
{
    kfree(bits);
}
EXPORT_SYMBOL(bitmap_free);

static void bitmap_modify(unsigned long *map, unsigned int start, int len, bool set)
{
    if (len <= 0) return;
    unsigned long end = (unsigned long)start + len;
    unsigned long i = BIT_WORD(start), last = BIT_WORD(end - 1);
    unsigned long mask = ~0UL << (start % BITS_PER_LONG);
    for (; i <= last; ++i) {
        if (i == last) mask &= BITMAP_LAST_WORD_MASK(end);
        if (set) map[i] |= mask;
        else map[i] &= ~mask;
        mask = ~0UL;
    }
}

void bitmap_set(unsigned long *map, unsigned int start, int len)
{
    bitmap_modify(map, start, len, true);
}
EXPORT_SYMBOL(bitmap_set);
void bitmap_clear(unsigned long *map, unsigned int start, int len)
{
    bitmap_modify(map, start, len, false);
}
EXPORT_SYMBOL(bitmap_clear);

void bitmap_or(unsigned long *dst, const unsigned long *a, const unsigned long *b, unsigned int bits)
{
    for (unsigned int i = 0; i < BITS_TO_LONGS(bits); ++i) dst[i] = a[i] | b[i];
}
EXPORT_SYMBOL(bitmap_or);

static bool bitmap_intersection(unsigned long *dst, const unsigned long *a, const unsigned long *b,
                                unsigned int bits, bool invert)
{
    unsigned long result = 0;
    unsigned long count = BITS_TO_LONGS(bits);
    for (unsigned long i = 0; i < count; ++i) {
        unsigned long word = a[i] & (invert ? ~b[i] : b[i]);
        if (i + 1 == count) word &= BITMAP_LAST_WORD_MASK(bits);
        result |= dst[i] = word;
    }
    return result != 0;
}

bool bitmap_and(unsigned long *dst, const unsigned long *a, const unsigned long *b, unsigned int bits)
{
    return bitmap_intersection(dst, a, b, bits, false);
}
EXPORT_SYMBOL(bitmap_and);
bool bitmap_andnot(unsigned long *dst, const unsigned long *a, const unsigned long *b, unsigned int bits)
{
    return bitmap_intersection(dst, a, b, bits, true);
}
EXPORT_SYMBOL(bitmap_andnot);

unsigned long bitmap_find_next_zero_area_off(unsigned long *map, unsigned long size,
                                             unsigned long start, unsigned int nr,
                                             unsigned long align_mask, unsigned long align_offset)
{
    while (start < size) {
        unsigned long pos = find_next_zero_bit(map, size, start);
        unsigned long aligned = ((pos + align_offset + align_mask) & ~align_mask) - align_offset;
        if (aligned < pos || aligned >= size || nr > size - aligned) return size;
        unsigned long next = find_next_bit(map, aligned + nr, aligned);
        if (next == aligned + nr) return aligned;
        start = next + 1;
    }
    return size;
}
EXPORT_SYMBOL(bitmap_find_next_zero_area_off);
