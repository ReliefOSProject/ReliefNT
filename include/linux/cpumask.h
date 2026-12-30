/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_CPUMASK_H
#define __LINUX_CPUMASK_H
#include <linux/smp.h>
#include <linux/bitmap.h>
#include <linux/bitops.h>

typedef struct cpumask { DECLARE_BITMAP(bits, NR_CPUS); } cpumask_t;
typedef struct cpumask cpumask_var_t[1];
#define cpumask_bits(mask) ((mask)->bits)
#define nr_cpumask_bits NR_CPUS
#define cpumask_pr_args(mask) (int)nr_cpu_ids, cpumask_bits(mask)
static inline int cpumask_parse(const char *buf, struct cpumask *mask)
{
    return bitmap_parse(buf, strlen(buf), cpumask_bits(mask), nr_cpu_ids);
}
static inline int cpulist_parse(const char *buf, struct cpumask *mask)
{
    return bitmap_parselist(buf, cpumask_bits(mask), nr_cpu_ids);
}
static inline int cpumask_parse_user(const char __user *buf, int len, struct cpumask *mask)
{
    return bitmap_parse_user(buf, len, cpumask_bits(mask), nr_cpu_ids);
}
static inline int cpumask_parselist_user(const char __user *buf, int len, struct cpumask *mask)
{
    return bitmap_parselist_user(buf, len, cpumask_bits(mask), nr_cpu_ids);
}

extern struct cpumask __cpu_online_mask, __cpu_possible_mask, __cpu_present_mask;
#define cpu_online_mask ((const struct cpumask *)&__cpu_online_mask)
#define cpu_possible_mask ((const struct cpumask *)&__cpu_possible_mask)
#define cpu_present_mask ((const struct cpumask *)&__cpu_present_mask)
#define cpu_all_mask cpu_possible_mask
extern const unsigned long cpu_bit_bitmap[BITS_PER_LONG + 1][BITS_TO_LONGS(NR_CPUS)];
static inline const struct cpumask *cpumask_of(unsigned int cpu)
{
    return (const struct cpumask *)&cpu_bit_bitmap[1 + cpu % BITS_PER_LONG][0] -
           (cpu / BITS_PER_LONG);
}
static inline void cpumask_clear(struct cpumask *dst) { bitmap_zero(dst->bits, NR_CPUS); }
static inline void cpumask_setall(struct cpumask *dst) { bitmap_fill(dst->bits, nr_cpu_ids); }
static inline void cpumask_set_cpu(unsigned int cpu, struct cpumask *mask)
{
    if (cpu < NR_CPUS) set_bit(cpu, mask->bits);
}
static inline void cpumask_clear_cpu(unsigned int cpu, struct cpumask *mask)
{
    if (cpu < NR_CPUS) clear_bit(cpu, mask->bits);
}
static inline bool cpumask_test_cpu(unsigned int cpu, const struct cpumask *mask)
{
    return cpu < NR_CPUS && test_bit(cpu, mask->bits);
}
static inline unsigned int cpumask_first(const struct cpumask *mask)
{
    return find_first_bit(mask->bits, nr_cpu_ids);
}
static inline unsigned int cpumask_next(int cpu, const struct cpumask *mask)
{
    return find_next_bit(mask->bits, nr_cpu_ids, cpu + 1);
}
static inline void cpumask_copy(struct cpumask *dst, const struct cpumask *src)
{
    bitmap_copy(dst->bits, src->bits, NR_CPUS);
}
static inline unsigned int cpumask_weight(const struct cpumask *mask)
{
    return bitmap_weight(mask->bits, nr_cpu_ids);
}
static inline bool cpumask_empty(const struct cpumask *mask)
{
    return bitmap_empty(mask->bits, nr_cpu_ids);
}
static inline bool cpumask_subset(const struct cpumask *a, const struct cpumask *b)
{
    return bitmap_subset(a->bits, b->bits, nr_cpu_ids);
}
static inline bool cpumask_equal(const struct cpumask *a, const struct cpumask *b)
{
    return cpumask_subset(a, b) && cpumask_subset(b, a);
}
static inline bool cpumask_intersects(const struct cpumask *a, const struct cpumask *b)
{
    for (unsigned int i = 0; i < BITS_TO_LONGS(NR_CPUS); ++i)
        if (a->bits[i] & b->bits[i]) return true;
    return false;
}
static inline bool cpumask_and(struct cpumask *dst, const struct cpumask *a, const struct cpumask *b)
{
    for (unsigned int i = 0; i < BITS_TO_LONGS(NR_CPUS); ++i)
        dst->bits[i] = a->bits[i] & b->bits[i];
    return !cpumask_empty(dst);
}
static inline void cpumask_or(struct cpumask *dst, const struct cpumask *a, const struct cpumask *b)
{
    for (unsigned int i = 0; i < BITS_TO_LONGS(NR_CPUS); ++i)
        dst->bits[i] = a->bits[i] | b->bits[i];
}
#define cpumask_any(mask) cpumask_first(mask)
#define for_each_cpu(cpu, mask) for_each_set_bit(cpu, cpumask_bits(mask), nr_cpu_ids)
#define for_each_online_cpu(cpu) for_each_cpu(cpu, cpu_online_mask)
#define for_each_present_cpu(cpu) for_each_cpu(cpu, cpu_present_mask)
#endif
