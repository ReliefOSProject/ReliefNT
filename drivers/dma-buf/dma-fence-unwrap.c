/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-fence-unwrap.h>
#include <linux/export.h>
#include <linux/xarray.h>

static struct dma_fence *first_payload(struct dma_fence_unwrap *cursor)
{
    cursor->array = dma_fence_chain_contained(cursor->chain);
    cursor->index = 0;
    return dma_fence_array_first(cursor->array);
}

/** @brief The iterator owns the chain link. A premature exit must drop cursor->chain. */
struct dma_fence *dma_fence_unwrap_first(struct dma_fence *head, struct dma_fence_unwrap *cursor)
{
    cursor->chain = dma_fence_get(head);
    return first_payload(cursor);
}
EXPORT_SYMBOL_GPL(dma_fence_unwrap_first);

struct dma_fence *dma_fence_unwrap_next(struct dma_fence_unwrap *cursor)
{
    struct dma_fence *next = dma_fence_array_next(cursor->array, ++cursor->index);
    if (next) return next;
    cursor->chain = dma_fence_chain_walk(cursor->chain);
    return first_payload(cursor);
}
EXPORT_SYMBOL_GPL(dma_fence_unwrap_next);

/** @brief Retain only the latest pending fence on each ordered timeline.
 * Empty results carry the completion time of the last completed input.
 */
struct dma_fence *__dma_fence_unwrap_merge(unsigned int count, struct dma_fence **fences,
                                            struct dma_fence_unwrap *cursors)
{
    struct xarray pending;
    xa_init(&pending);
    unsigned int n = 0;
    unsigned long index;
    ktime_t latest = 0;
    struct dma_fence *f, *out = NULL;
    for (unsigned int i = 0; i < count; ++i) {
        dma_fence_unwrap_for_each(f, &cursors[i], fences[i]) {
            if (dma_fence_is_signaled(f)) {
                ktime_t time = dma_fence_timestamp(f);
                if (time > latest) latest = time;
                continue;
            }
            struct dma_fence *prev = xa_load(&pending, f->context);
            if (prev && !dma_fence_is_later(f, prev)) continue;
            if (n == INT32_MAX || xa_err(xa_store(&pending, f->context, f, GFP_KERNEL))) {
                dma_fence_put(cursors[i].chain);
                goto release;
            }
            dma_fence_get(f);
            if (!prev) ++n;
            dma_fence_put(prev);
        }
    }
    if (!n) out = dma_fence_allocate_private_stub(latest);
    else if (n == 1) {
        xa_for_each(&pending, index, f) out = dma_fence_get(f);
    } else {
        struct dma_fence **items = kmalloc_array(n, sizeof(*items), GFP_KERNEL);
        if (!items) goto release;
        unsigned int at = 0;
        xa_for_each(&pending, index, f) items[at++] = f;
        struct dma_fence_array *array = dma_fence_array_create(n, items, dma_fence_context_alloc(1), 1, false);
        if (array) {
            xa_destroy(&pending);
            return &array->base;
        }
        kfree(items);
    }
release:
    xa_for_each(&pending, index, f) dma_fence_put(f);
    xa_destroy(&pending);
    return out;
}
EXPORT_SYMBOL_GPL(__dma_fence_unwrap_merge);
