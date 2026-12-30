/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IDR_H
#define RELIEFNT_LINUX_IDR_H
#include <linux/gfp_types.h>
#include <linux/spinlock.h>

struct idr_entry;
struct idr {
    struct idr_entry *entries;
    unsigned int count, capacity, idr_base;
};

#define IDR_INIT_BASE(name, base) { .idr_base = (base) }
#define IDR_INIT(name) IDR_INIT_BASE(name, 0)
#define DEFINE_IDR(name) struct idr name = IDR_INIT(name)
static inline void idr_init_base(struct idr *idr, int base)
{
    *idr = (struct idr)IDR_INIT_BASE(idr, base);
}
static inline void idr_init(struct idr *idr) { idr_init_base(idr, 0); }
static inline bool idr_is_empty(const struct idr *idr) { return !idr->count; }

/* Serialize writers and lookups externally. An IDR owns its index only. */
int idr_alloc(struct idr *idr, void *ptr, int start, int end, gfp_t gfp);
void *idr_find(const struct idr *idr, unsigned long id);
void *idr_get_next(struct idr *idr, int *nextid);
void *idr_remove(struct idr *idr, unsigned long id);
void *idr_replace(struct idr *idr, void *ptr, unsigned long id);
void idr_destroy(struct idr *idr);
#define idr_for_each_entry(idr, entry, id) \
    for ((id) = 0; ((entry) = idr_get_next((idr), &(id))) != NULL; (id) += 1U)

struct ida {
    spinlock_t lock;
    struct idr ids;
};
#define IDA_INIT(name) { .lock = __SPIN_LOCK_UNLOCKED(name.lock), .ids = IDR_INIT(name.ids) }
#define DEFINE_IDA(name) struct ida name = IDA_INIT(name)
static inline void ida_init(struct ida *ida)
{
    spin_lock_init(&ida->lock);
    idr_init(&ida->ids);
}
int ida_alloc_range(struct ida *ida, unsigned int min, unsigned int max, gfp_t gfp);
void ida_free(struct ida *ida, unsigned int id);
void ida_destroy(struct ida *ida);
static inline int ida_alloc(struct ida *ida, gfp_t gfp)
{
    return ida_alloc_range(ida, 0, ~0U, gfp);
}
static inline int ida_alloc_min(struct ida *ida, unsigned int min, gfp_t gfp)
{
    return ida_alloc_range(ida, min, ~0U, gfp);
}
static inline int ida_alloc_max(struct ida *ida, unsigned int max, gfp_t gfp)
{
    return ida_alloc_range(ida, 0, max, gfp);
}
static inline bool ida_is_empty(const struct ida *ida) { return idr_is_empty(&ida->ids); }
#endif
