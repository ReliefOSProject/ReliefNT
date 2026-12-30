/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_U64_STATS_SYNC_H
#define _LINUX_U64_STATS_SYNC_H
#include <linux/types.h>
#include <linux/irqflags.h>

/* Naturally aligned 64-bit accesses are atomic on the native x86-64 ABI. */
struct u64_stats_sync {};
typedef struct { u64 v; } u64_stats_t;
static inline void u64_stats_init(struct u64_stats_sync *syncp) { (void)syncp; }
static inline void u64_stats_update_begin(struct u64_stats_sync *syncp) { (void)syncp; }
static inline void u64_stats_update_end(struct u64_stats_sync *syncp) { (void)syncp; }
static inline unsigned long u64_stats_update_begin_irqsave(struct u64_stats_sync *syncp)
{
    unsigned long flags;
    local_irq_save(flags);
    u64_stats_update_begin(syncp);
    return flags;
}
static inline void u64_stats_update_end_irqrestore(struct u64_stats_sync *syncp, unsigned long flags)
{
    u64_stats_update_end(syncp);
    local_irq_restore(flags);
}
static inline unsigned int u64_stats_fetch_begin(const struct u64_stats_sync *s) { (void)s; return 0; }
static inline bool u64_stats_fetch_retry(const struct u64_stats_sync *s, unsigned int seq)
{ (void)s; (void)seq; return false; }
static inline u64 u64_stats_read(const u64_stats_t *v) { return __atomic_load_n(&v->v, __ATOMIC_RELAXED); }
static inline void u64_stats_set(u64_stats_t *v, u64 n) { __atomic_store_n(&v->v,n,__ATOMIC_RELAXED); }
static inline void u64_stats_add(u64_stats_t *v, unsigned long n)
{ __atomic_fetch_add(&v->v,n,__ATOMIC_RELAXED); }
static inline void u64_stats_inc(u64_stats_t *v) { u64_stats_add(v,1); }
#endif
