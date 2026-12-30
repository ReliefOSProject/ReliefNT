/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-fence-array.h>
#include <linux/export.h>
#include <linux/slab.h>

#define SIGNAL_ANY (1UL << DMA_FENCE_FLAG_USER_BITS)
#define SIGNAL_ENABLED (1UL << DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT)

static const char *array_name(struct dma_fence *f)
{
    (void)f;
    return "dma_fence_array";
}

static void array_complete(struct irq_work *work)
{
    struct dma_fence_array *array = container_of(work, struct dma_fence_array, work);
    dma_fence_signal(&array->base);
    dma_fence_put(&array->base);
}

static void record_error(struct dma_fence *f, int error)
{
    int expected = 0;
    if (error < 0)
        __atomic_compare_exchange_n(&f->error, &expected, error, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

static bool child_done(struct dma_fence_array *array, struct dma_fence *child)
{
    if (array->base.flags & SIGNAL_ANY) {
        if (atomic_cmpxchg(&array->num_pending, 1, 0) != 1) return false;
        record_error(&array->base, child->error);
        return true;
    }
    record_error(&array->base, child->error);
    return atomic_dec_and_test(&array->num_pending);
}

static void array_callback(struct dma_fence *child, struct dma_fence_cb *cb)
{
    struct dma_fence_array *array = container_of(cb, struct dma_fence_array_cb, cb)->array;
    /* Never enter the parent lock from a child signal callback. The final
     * callback transfers its reference to interrupt work. */
    if (child_done(array, child) && irq_work_queue(&array->work)) return;
    dma_fence_put(&array->base);
}

static bool array_enable(struct dma_fence *f)
{
    struct dma_fence_array *array = to_dma_fence_array(f);
    for (unsigned int i = 0; i < array->num_fences; ++i) {
        struct dma_fence_array_cb *cb = &array->callbacks[i];
        cb->array = array;
        dma_fence_get(f);
        if (!dma_fence_add_callback(array->fences[i], &cb->cb, array_callback)) continue;
        dma_fence_put(f);
        if (child_done(array, array->fences[i])) return false;
    }
    return atomic_read(&array->num_pending) > 0;
}

static bool array_signaled(struct dma_fence *f)
{
    struct dma_fence_array *array = to_dma_fence_array(f);
    unsigned long flags = __atomic_load_n(&f->flags, __ATOMIC_ACQUIRE);
    if (flags & SIGNAL_ENABLED) return !atomic_read(&array->num_pending);
    bool any = flags & SIGNAL_ANY;
    for (unsigned int i = 0; i < array->num_fences; ++i) {
        struct dma_fence *child = array->fences[i];
        if (dma_fence_is_signaled(child)) {
            record_error(f, child->error);
            if (any) return true;
        } else if (!any) return false;
    }
    return !any;
}

static void array_deadline(struct dma_fence *f, ktime_t deadline)
{
    struct dma_fence_array *array = to_dma_fence_array(f);
    for (unsigned int i = 0; i < array->num_fences; ++i)
        dma_fence_set_deadline(array->fences[i], deadline);
}

static void array_release(struct dma_fence *f)
{
    struct dma_fence_array *array = to_dma_fence_array(f);
    for (unsigned int i = 0; i < array->num_fences; ++i)
        dma_fence_put(array->fences[i]);
    kfree(array->fences);
    kfree(array);
}

const struct dma_fence_ops dma_fence_array_ops = {
    .get_driver_name = array_name, .get_timeline_name = array_name,
    .enable_signaling = array_enable, .signaled = array_signaled,
    .set_deadline = array_deadline, .release = array_release,
};
EXPORT_SYMBOL(dma_fence_array_ops);

struct dma_fence_array *dma_fence_array_alloc(int n)
{
    if (n <= 0) return NULL;
    return kzalloc(sizeof(struct dma_fence_array) + (size_t)n * sizeof(struct dma_fence_array_cb),
                   GFP_KERNEL);
}
EXPORT_SYMBOL(dma_fence_array_alloc);

void dma_fence_array_init(struct dma_fence_array *array, int n, struct dma_fence **items,
                          u64 context, unsigned int seqno, bool any)
{
    spin_lock_init(&array->lock);
    dma_fence_init(&array->base, &dma_fence_array_ops, &array->lock, context, seqno);
    if (any) array->base.flags |= SIGNAL_ANY;
    array->fences = items;
    array->num_fences = n;
    atomic_set(&array->num_pending, any ? 1 : n);
    init_irq_work(&array->work, array_complete);
}
EXPORT_SYMBOL(dma_fence_array_init);

/** @brief Transfer a caller-allocated vector of owned fence references on success. */
struct dma_fence_array *dma_fence_array_create(int n, struct dma_fence **items, u64 context,
                                               unsigned int seqno, bool any)
{
    if (!items) return NULL;
    struct dma_fence_array *array = dma_fence_array_alloc(n);
    if (array) dma_fence_array_init(array, n, items, context, seqno, any);
    return array;
}
EXPORT_SYMBOL(dma_fence_array_create);

bool dma_fence_match_context(struct dma_fence *fence, u64 context)
{
    struct dma_fence *child;
    unsigned int i;
    dma_fence_array_for_each(child, i, fence)
        if (child->context != context) return false;
    return true;
}
EXPORT_SYMBOL(dma_fence_match_context);

struct dma_fence *dma_fence_array_first(struct dma_fence *head)
{
    struct dma_fence_array *array = to_dma_fence_array(head);
    return array ? array->fences[0] : head;
}
EXPORT_SYMBOL(dma_fence_array_first);

struct dma_fence *dma_fence_array_next(struct dma_fence *head, unsigned int index)
{
    struct dma_fence_array *array = to_dma_fence_array(head);
    return array && index < array->num_fences ? array->fences[index] : NULL;
}
EXPORT_SYMBOL(dma_fence_array_next);
