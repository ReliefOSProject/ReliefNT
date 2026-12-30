/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/idr.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>

/* Sparse sorted index. Entries with NULL values still reserve their IDs. */
struct idr_entry { unsigned int id; void *ptr; };

static unsigned lower_bound(const struct idr *idr, unsigned long id)
{
    unsigned lo = 0, hi = idr->count;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (idr->entries[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/** @brief Allocate the lowest available ID in [start, end), with zero end unbounded.
 * @return Nonnegative ID or errno. Growth failure leaves all mappings intact.
 */
int idr_alloc(struct idr *idr, void *ptr, int start, int end, gfp_t gfp)
{
    if (start < 0) return -EINVAL;
    unsigned int first = (unsigned)start < idr->idr_base ? idr->idr_base : (unsigned)start;
    unsigned int limit = end > 0 ? (unsigned)end : (unsigned)INT32_MAX + 1;
    if (first >= limit) return -ENOSPC;
    unsigned int begin = lower_bound(idr, first), pos = begin, hi = idr->count;
    /* A contiguous run has a constant difference between ID and index. */
    while (pos < hi) {
        unsigned mid = pos + (hi - pos) / 2;
        if (idr->entries[mid].id == first + (mid - begin)) pos = mid + 1;
        else hi = mid;
    }
    unsigned int id = first + (pos - begin);
    if (id >= limit) return -ENOSPC;
    if (idr->count == idr->capacity) {
        unsigned capacity = idr->capacity ? idr->capacity * 2 : 8;
        if (capacity <= idr->capacity) return -ENOMEM;
        struct idr_entry *next = kmalloc_array(capacity, sizeof(*next), gfp);
        if (!next) return -ENOMEM;
        if (idr->count)
            __builtin_memcpy(next, idr->entries, idr->count * sizeof(*next));
        kfree(idr->entries);
        idr->entries = next;
        idr->capacity = capacity;
    }
    struct idr_entry *slot = idr->entries + pos;
    __builtin_memmove(slot + 1, slot, (idr->count - pos) * sizeof(*slot));
    *slot = (struct idr_entry){id, ptr};
    ++idr->count;
    return id;
}
EXPORT_SYMBOL(idr_alloc);

void *idr_find(const struct idr *idr, unsigned long id)
{
    unsigned pos = lower_bound(idr, id);
    return pos != idr->count && idr->entries[pos].id == id ? idr->entries[pos].ptr : NULL;
}
EXPORT_SYMBOL(idr_find);

void *idr_get_next(struct idr *idr, int *nextid)
{
    if (*nextid < 0) return NULL;
    for (unsigned pos = lower_bound(idr, *nextid); pos < idr->count; ++pos) {
        if (!idr->entries[pos].ptr) continue;
        *nextid = idr->entries[pos].id;
        return idr->entries[pos].ptr;
    }
    return NULL;
}
EXPORT_SYMBOL(idr_get_next);

void *idr_replace(struct idr *idr, void *ptr, unsigned long id)
{
    unsigned pos = lower_bound(idr, id);
    if (pos == idr->count || idr->entries[pos].id != id) return ERR_PTR(-ENOENT);
    void *old = idr->entries[pos].ptr;
    idr->entries[pos].ptr = ptr;
    return old;
}
EXPORT_SYMBOL(idr_replace);

void *idr_remove(struct idr *idr, unsigned long id)
{
    unsigned pos = lower_bound(idr, id);
    if (pos == idr->count || idr->entries[pos].id != id) return NULL;
    struct idr_entry *slot = idr->entries + pos;
    void *ptr = slot->ptr;
    --idr->count;
    __builtin_memmove(slot, slot + 1, (idr->count - pos) * sizeof(*slot));
    return ptr;
}
EXPORT_SYMBOL(idr_remove);

void idr_destroy(struct idr *idr)
{
    kfree(idr->entries);
    idr_init_base(idr, idr->idr_base);
}
EXPORT_SYMBOL(idr_destroy);

/** @brief Reserve the first free nonnegative integer in the inclusive range. */
int ida_alloc_range(struct ida *ida, unsigned int min, unsigned int max, gfp_t gfp)
{
    unsigned long flags;
    if (min > INT32_MAX || min > max) return -ENOSPC;
    spin_lock_irqsave(&ida->lock, flags);
    int id = idr_alloc(&ida->ids, NULL, min, max >= INT32_MAX ? 0 : (int)max + 1,
                       gfp & ~__GFP_DIRECT_RECLAIM);
    spin_unlock_irqrestore(&ida->lock, flags);
    return id;
}
EXPORT_SYMBOL(ida_alloc_range);

void ida_free(struct ida *ida, unsigned int id)
{
    unsigned long flags;
    spin_lock_irqsave(&ida->lock, flags);
    idr_remove(&ida->ids, id);
    spin_unlock_irqrestore(&ida->lock, flags);
}
EXPORT_SYMBOL(ida_free);

void ida_destroy(struct ida *ida)
{
    unsigned long flags;
    spin_lock_irqsave(&ida->lock, flags);
    idr_destroy(&ida->ids);
    spin_unlock_irqrestore(&ida->lock, flags);
}
EXPORT_SYMBOL(ida_destroy);
