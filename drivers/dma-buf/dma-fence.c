/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-fence.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>

#define SIGNALED (1ul << DMA_FENCE_FLAG_SIGNALED_BIT)
#define ENABLED (1ul << DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT)

u64 dma_fence_context_alloc(unsigned num)
{
    static u64 next_context = 1;
    return __atomic_fetch_add(&next_context, num, __ATOMIC_RELAXED);
}
EXPORT_SYMBOL(dma_fence_context_alloc);

void dma_fence_init(struct dma_fence *f, const struct dma_fence_ops *ops,
                    spinlock_t *lock, u64 context, u64 seqno)
{
    *f = (struct dma_fence){.ops = ops, .lock = lock, .context = context, .seqno = seqno};
    INIT_LIST_HEAD(&f->cb_list);
    kref_init(&f->refcount);
}
EXPORT_SYMBOL(dma_fence_init);

static const char *stub_name(struct dma_fence *f)
{
    (void)f;
    return "stub";
}

/** @brief Return a retained, permanently signaled fence for retired dependencies. */
struct dma_fence *dma_fence_get_stub(void)
{
    static DEFINE_SPINLOCK(lock);
    static const struct dma_fence_ops ops = {
        .get_driver_name = stub_name, .get_timeline_name = stub_name,
    };
    static struct dma_fence stub;
    unsigned long flags;
    spin_lock_irqsave(&lock, flags);
    if (!stub.ops) {
        dma_fence_init(&stub, &ops, &lock, 0, 0);
        dma_fence_signal_locked(&stub);
    }
    dma_fence_get(&stub);
    spin_unlock_irqrestore(&lock, flags);
    return &stub;
}
EXPORT_SYMBOL(dma_fence_get_stub);

/* Publish terminal data before notifying observers. Callbacks run under
 * the fence lock with interrupts masked and may release their own storage. */
int dma_fence_signal_timestamp_locked(struct dma_fence *f, ktime_t timestamp)
{
    if (!f || (f->flags & SIGNALED)) return -EINVAL;
    f->timestamp = timestamp;
    __atomic_fetch_or(&f->flags, SIGNALED | (1ul << DMA_FENCE_FLAG_TIMESTAMP_BIT), __ATOMIC_RELEASE);
    while (!list_empty(&f->cb_list)) {
        struct dma_fence_cb *cb = list_first_entry(&f->cb_list, struct dma_fence_cb, node);
        list_del_init(&cb->node);
        cb->func(f, cb);
    }
    return 0;
}
EXPORT_SYMBOL(dma_fence_signal_timestamp_locked);

int dma_fence_signal_timestamp(struct dma_fence *f, ktime_t timestamp)
{
    if (!f) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(f->lock, flags);
    int ret = dma_fence_signal_timestamp_locked(f, timestamp);
    spin_unlock_irqrestore(f->lock, flags);
    return ret;
}
EXPORT_SYMBOL(dma_fence_signal_timestamp);

int dma_fence_signal_locked(struct dma_fence *f)
{
    return dma_fence_signal_timestamp_locked(f, ktime_get());
}
EXPORT_SYMBOL(dma_fence_signal_locked);

int dma_fence_signal(struct dma_fence *f)
{
    return dma_fence_signal_timestamp(f, ktime_get());
}
EXPORT_SYMBOL(dma_fence_signal);

bool dma_fence_is_signaled_locked(struct dma_fence *f)
{
    if (f->flags & SIGNALED) return true;
    if (!f->ops->signaled || !f->ops->signaled(f)) return false;
    dma_fence_signal_locked(f);
    return true;
}
EXPORT_SYMBOL(dma_fence_is_signaled_locked);

bool dma_fence_is_signaled(struct dma_fence *f)
{
    if (__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE) & SIGNALED) return true;
    if (!f->ops->signaled || !f->ops->signaled(f)) return false;
    dma_fence_signal(f);
    return true;
}
EXPORT_SYMBOL(dma_fence_is_signaled);

int dma_fence_get_status(struct dma_fence *f)
{
    unsigned long flags;
    spin_lock_irqsave(f->lock, flags);
    int ret = dma_fence_get_status_locked(f);
    spin_unlock_irqrestore(f->lock, flags);
    return ret;
}
EXPORT_SYMBOL(dma_fence_get_status);

static bool enable_locked(struct dma_fence *f)
{
    if (f->flags & SIGNALED) return false;
    if (__atomic_fetch_or(&f->flags, ENABLED, __ATOMIC_RELAXED) & ENABLED) return true;
    if (f->ops->enable_signaling && !f->ops->enable_signaling(f)) {
        dma_fence_signal_locked(f);
        return false;
    }
    return !(f->flags & SIGNALED);
}

void dma_fence_enable_sw_signaling(struct dma_fence *f)
{
    unsigned long flags;
    spin_lock_irqsave(f->lock, flags);
    enable_locked(f);
    spin_unlock_irqrestore(f->lock, flags);
}
EXPORT_SYMBOL(dma_fence_enable_sw_signaling);

int dma_fence_add_callback(struct dma_fence *f, struct dma_fence_cb *cb, dma_fence_func_t fn)
{
    if (!f || !cb || !fn) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(f->lock, flags);
    bool pending = enable_locked(f);
    if (pending) {
        cb->func = fn;
        list_add_tail(&cb->node, &f->cb_list);
    } else {
        INIT_LIST_HEAD(&cb->node);
    }
    spin_unlock_irqrestore(f->lock, flags);
    return pending ? 0 : -ENOENT;
}
EXPORT_SYMBOL(dma_fence_add_callback);

bool dma_fence_remove_callback(struct dma_fence *f, struct dma_fence_cb *cb)
{
    unsigned long flags;
    spin_lock_irqsave(f->lock, flags);
    bool linked = !list_empty(&cb->node);
    if (linked) list_del_init(&cb->node);
    spin_unlock_irqrestore(f->lock, flags);
    return linked;
}
EXPORT_SYMBOL(dma_fence_remove_callback);

void dma_fence_release(struct kref *ref)
{
    struct dma_fence *f = container_of(ref, struct dma_fence, refcount);
    if (!list_empty(&f->cb_list)) {
        dma_fence_set_error(f, -EDEADLK);
        dma_fence_signal(f);
    }
    if (f->ops->release) f->ops->release(f);
    else kfree(f);
}
EXPORT_SYMBOL(dma_fence_release);
