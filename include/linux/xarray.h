/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_XARRAY_H
#define _LINUX_XARRAY_H
#include <linux/gfp_types.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/err.h>

typedef unsigned int xa_mark_t;
#define XA_MARK_0 0U
#define XA_MARK_1 1U
#define XA_MARK_2 2U
#define XA_MARK_MAX XA_MARK_2
#define XA_PRESENT 8U
#define XA_FREE_MARK XA_MARK_0
#define XA_FLAGS_LOCK_IRQ 1U
#define XA_FLAGS_LOCK_BH 2U
#define XA_FLAGS_TRACK_FREE 4U
#define XA_FLAGS_ZERO_BUSY 8U
#define XA_FLAGS_ALLOC_WRAPPED 16U
#define XA_FLAGS_ACCOUNT 32U
#define XA_FLAGS_MARK(mark) (1U << (26 + (mark)))
#define XA_FLAGS_ALLOC (XA_FLAGS_TRACK_FREE | XA_FLAGS_MARK(XA_FREE_MARK))
#define XA_FLAGS_ALLOC1 (XA_FLAGS_TRACK_FREE | XA_FLAGS_ZERO_BUSY)
#define XA_CHUNK_SHIFT 6
#define XA_CHUNK_SIZE (1UL << XA_CHUNK_SHIFT)
#define XA_CHUNK_MASK (XA_CHUNK_SIZE - 1)

struct xa_limit { u32 min, max; };
#define XA_LIMIT(low, high) ((struct xa_limit){.min = (low), .max = (high)})
#define xa_limit_32b XA_LIMIT(0, UINT32_MAX)
#define xa_limit_31b XA_LIMIT(0, INT32_MAX)

struct xarray {
    spinlock_t xa_lock;
    gfp_t xa_flags;
    void __rcu *xa_head;
};
#define XARRAY_INIT(name, flags) { .xa_lock = __SPIN_LOCK_UNLOCKED(name.xa_lock), .xa_flags = (flags) }
#define DEFINE_XARRAY_FLAGS(name, flags) struct xarray name = XARRAY_INIT(name, flags)
#define DEFINE_XARRAY(name) DEFINE_XARRAY_FLAGS(name, 0)
#define DEFINE_XARRAY_ALLOC(name) DEFINE_XARRAY_FLAGS(name, XA_FLAGS_ALLOC)
#define DEFINE_XARRAY_ALLOC1(name) DEFINE_XARRAY_FLAGS(name, XA_FLAGS_ALLOC1)

static inline void xa_init_flags(struct xarray *xa, gfp_t flags)
{
    spin_lock_init(&xa->xa_lock);
    xa->xa_flags = flags;
    RCU_INIT_POINTER(xa->xa_head, NULL);
}
static inline void xa_init(struct xarray *xa) { xa_init_flags(xa, 0); }
static inline bool xa_empty(const struct xarray *xa) { return !rcu_access_pointer(xa->xa_head); }
static inline void *xa_mk_value(unsigned long v) { return (void *)((v << 1) | 1); }
static inline bool xa_is_value(const void *v) { return (unsigned long)v & 1; }
static inline unsigned long xa_to_value(const void *v) { return (unsigned long)v >> 1; }
static inline void *xa_mk_internal(unsigned long v) { return (void *)((v << 2) | 2); }
static inline bool xa_is_internal(const void *v) { return ((unsigned long)v & 3) == 2; }
static inline unsigned long xa_to_internal(const void *v) { return (unsigned long)v >> 2; }
#define XA_ZERO_ENTRY xa_mk_internal(257)
#define XA_RETRY_ENTRY xa_mk_internal(256)
static inline bool xa_is_zero(const void *v) { return v == XA_ZERO_ENTRY; }
static inline bool xa_is_err(const void *v)
{
    return xa_is_internal(v) && (unsigned long)v >= (unsigned long)xa_mk_internal(-MAX_ERRNO);
}
static inline int xa_err(const void *v) { return xa_is_err(v) ? (int)((long)v >> 2) : 0; }
#define xa_lock(xa) spin_lock(&(xa)->xa_lock)
#define xa_unlock(xa) spin_unlock(&(xa)->xa_lock)
#define xa_lock_irqsave(xa, flags) spin_lock_irqsave(&(xa)->xa_lock, flags)
#define xa_unlock_irqrestore(xa, flags) spin_unlock_irqrestore(&(xa)->xa_lock, flags)

void *xa_load(struct xarray *xa, unsigned long index);
void *xa_store(struct xarray *xa, unsigned long index, void *value, gfp_t gfp);
void *__xa_store(struct xarray *xa, unsigned long index, void *value, gfp_t gfp);
void *xa_erase(struct xarray *xa, unsigned long index);
void *__xa_erase(struct xarray *xa, unsigned long index);
void *__xa_cmpxchg(struct xarray *xa, unsigned long index, void *old, void *value, gfp_t gfp);
int __xa_insert(struct xarray *xa, unsigned long index, void *value, gfp_t gfp);
int __xa_alloc(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit, gfp_t gfp);
int __xa_alloc_cyclic(struct xarray *xa, u32 *id, void *entry, struct xa_limit limit,
                      u32 *next, gfp_t gfp);
void __xa_set_mark(struct xarray *xa, unsigned long index, xa_mark_t mark);
void __xa_clear_mark(struct xarray *xa, unsigned long index, xa_mark_t mark);
void xa_set_mark(struct xarray *xa, unsigned long index, xa_mark_t mark);
void xa_clear_mark(struct xarray *xa, unsigned long index, xa_mark_t mark);
bool xa_get_mark(struct xarray *xa, unsigned long index, xa_mark_t mark);
void *xa_find(struct xarray *xa, unsigned long *index, unsigned long max, xa_mark_t filter);
void *xa_find_after(struct xarray *xa, unsigned long *index, unsigned long max, xa_mark_t filter);
unsigned int xa_extract(struct xarray *xa, void **dst, unsigned long start, unsigned long max,
                        unsigned int n, xa_mark_t filter);
void xa_destroy(struct xarray *xa);

static inline void *xa_cmpxchg(struct xarray *xa, unsigned long idx, void *old, void *v, gfp_t gfp)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    void *ret = __xa_cmpxchg(xa, idx, old, v, gfp);
    xa_unlock_irqrestore(xa, flags);
    return ret;
}
static inline int xa_insert(struct xarray *xa, unsigned long idx, void *v, gfp_t gfp)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    int ret = __xa_insert(xa, idx, v, gfp);
    xa_unlock_irqrestore(xa, flags);
    return ret;
}
static inline int xa_alloc(struct xarray *xa, u32 *id, void *v, struct xa_limit limit, gfp_t gfp)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    int ret = __xa_alloc(xa, id, v, limit, gfp);
    xa_unlock_irqrestore(xa, flags);
    return ret;
}
static inline int xa_alloc_cyclic(struct xarray *xa, u32 *id, void *v, struct xa_limit limit,
                                   u32 *next, gfp_t gfp)
{
    unsigned long flags;
    xa_lock_irqsave(xa, flags);
    int ret = __xa_alloc_cyclic(xa, id, v, limit, next, gfp);
    xa_unlock_irqrestore(xa, flags);
    return ret;
}
static inline bool xa_marked(const struct xarray *xa, xa_mark_t mark)
{
    return mark <= XA_MARK_MAX && (__atomic_load_n(&xa->xa_flags, __ATOMIC_RELAXED) & XA_FLAGS_MARK(mark));
}
static inline int xa_reserve(struct xarray *xa, unsigned long index, gfp_t gfp)
{
    return xa_err(xa_cmpxchg(xa, index, NULL, XA_ZERO_ENTRY, gfp));
}
static inline void xa_release(struct xarray *xa, unsigned long index)
{
    (void)xa_cmpxchg(xa, index, XA_ZERO_ENTRY, NULL, GFP_NOWAIT);
}
#define xa_for_each_range(xa, idx, entry, lo, hi) \
    for ((idx) = (lo), (entry) = xa_find(xa, &(idx), hi, XA_PRESENT); (entry); \
         (entry) = xa_find_after(xa, &(idx), hi, XA_PRESENT))
#define xa_for_each_start(xa, idx, entry, lo) xa_for_each_range(xa, idx, entry, lo, ~0UL)
#define xa_for_each(xa, idx, entry) xa_for_each_start(xa, idx, entry, 0)
#define xa_for_each_marked(xa, idx, entry, filter) \
    for ((idx) = 0, (entry) = xa_find(xa, &(idx), ~0UL, filter); (entry); \
         (entry) = xa_find_after(xa, &(idx), ~0UL, filter))
#endif
