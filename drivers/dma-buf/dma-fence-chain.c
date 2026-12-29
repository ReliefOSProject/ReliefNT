/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-fence-chain.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <reliefnt/workqueue.h>

/** @brief Take the previous link while excluding concurrent history pruning. */
static struct dma_fence *previous(struct dma_fence_chain *chain)
{
    unsigned long flags;
    spin_lock_irqsave(&chain->links, flags);
    struct dma_fence *prev = dma_fence_get(chain->prev);
    spin_unlock_irqrestore(&chain->links, flags);
    return prev;
}

/** @brief Consume one iterator reference and return the previous pending link.
 * Finished payloads can be bypassed without dropping earlier pending work.
 * The original predecessor number survives for sparse point lookups.
 */
struct dma_fence *dma_fence_chain_walk(struct dma_fence *fence)
{
    struct dma_fence_chain *chain = to_dma_fence_chain(fence);
    struct dma_fence *prev = NULL;
    while (chain && (prev = previous(chain))) {
        if (!dma_fence_is_signaled(dma_fence_chain_contained(prev))) break;
        struct dma_fence_chain *link = to_dma_fence_chain(prev);
        struct dma_fence *next = link ? previous(link) : NULL;
        unsigned long flags;
        spin_lock_irqsave(&chain->links, flags);
        bool changed = chain->prev == prev;
        if (changed) chain->prev = next;
        spin_unlock_irqrestore(&chain->links, flags);
        dma_fence_put(changed ? prev : next);
        dma_fence_put(prev);
        prev = NULL;
    }
    dma_fence_put(fence);
    return prev;
}
EXPORT_SYMBOL(dma_fence_chain_walk);

/** @brief Advance an owned head reference to the requested point.
 * A NULL success denotes a point that has already retired. On error the
 * original reference stays with the caller. Zero selects the current head.
 */
int dma_fence_chain_find_seqno(struct dma_fence **fence, u64 seqno)
{
    if (!seqno) return 0;
    struct dma_fence_chain *head = to_dma_fence_chain(*fence);
    if (!head || head->base.seqno < seqno) return -EINVAL;
    u64 context = head->base.context;
    while (*fence && (*fence)->context == context) {
        struct dma_fence_chain *chain = to_dma_fence_chain(*fence);
        if (!chain || chain->prev_seqno < seqno) break;
        *fence = dma_fence_chain_walk(*fence);
    }
    return 0;
}
EXPORT_SYMBOL(dma_fence_chain_find_seqno);

static const char *chain_name(struct dma_fence *f)
{
    (void)f;
    return "chain";
}

static bool chain_signaled(struct dma_fence *head)
{
    struct dma_fence *iter;
    dma_fence_chain_for_each(iter, head) {
        if (!dma_fence_is_signaled(dma_fence_chain_contained(iter))) {
            dma_fence_put(iter);
            return false;
        }
    }
    return true;
}

/* Signaling callbacks run with the child lock held. Re-arm from a permanent
 * worker so chains never nest unrelated child locks or recurse down a timeline. */
static DEFINE_SPINLOCK(pending_lock);
static LIST_HEAD(pending_chains);
static void advance_chains(struct kernel_work *work, void *arg);
static struct kernel_work chain_work = KERNEL_WORK_INIT(advance_chains, NULL);

static void child_complete(struct dma_fence *child, struct dma_fence_cb *cb)
{
    (void)child;
    struct dma_fence_chain *chain = container_of(cb, struct dma_fence_chain, cb);
    unsigned long flags;
    spin_lock_irqsave(&pending_lock, flags);
    list_add_tail(&chain->pending, &pending_chains);
    spin_unlock_irqrestore(&pending_lock, flags);
    kernel_queue_work(&chain_work);
}

/** @brief Arm at most one child callback with an independent reference to the head. */
static bool chain_enable(struct dma_fence *head)
{
    struct dma_fence_chain *chain = to_dma_fence_chain(head);
    struct dma_fence *iter;
    dma_fence_chain_for_each(iter, head) {
        struct dma_fence *child = dma_fence_chain_contained(iter);
        if (dma_fence_is_signaled(child)) continue;
        dma_fence_get(head);
        if (!dma_fence_add_callback(child, &chain->cb, child_complete)) {
            dma_fence_put(iter);
            return true;
        }
        dma_fence_put(head);
    }
    return false;
}

static void advance_chains(struct kernel_work *work, void *arg)
{
    (void)arg;
    for (unsigned int budget = 0; budget < 128; ++budget) {
        unsigned long flags;
        spin_lock_irqsave(&pending_lock, flags);
        struct dma_fence_chain *chain = list_first_entry_or_null(&pending_chains,
                                                               struct dma_fence_chain, pending);
        if (chain) list_del_init(&chain->pending);
        spin_unlock_irqrestore(&pending_lock, flags);
        if (!chain) return;
        if (!dma_fence_is_signaled(&chain->base) && !chain_enable(&chain->base))
            dma_fence_signal(&chain->base);
        dma_fence_put(&chain->base);
    }
    kernel_queue_work(work);
}

/** @brief Iteratively release an exclusively owned prefix, even after a large reset. */
static void chain_release(struct dma_fence *f)
{
    struct dma_fence_chain *chain = to_dma_fence_chain(f);
    struct dma_fence *prev = chain->prev;
    while (prev && dma_fence_is_chain(prev) && kref_read(&prev->refcount) == 1) {
        struct dma_fence_chain *link = to_dma_fence_chain(prev);
        prev = link->prev;
        link->prev = NULL;
        dma_fence_put(&link->base);
    }
    dma_fence_put(prev);
    dma_fence_put(chain->fence);
    kfree(chain);
}

const struct dma_fence_ops dma_fence_chain_ops = {
    .use_64bit_seqno = true, .get_driver_name = chain_name, .get_timeline_name = chain_name,
    .enable_signaling = chain_enable, .signaled = chain_signaled, .release = chain_release,
};
EXPORT_SYMBOL(dma_fence_chain_ops);

/** @brief Consume the previous head and payload references, publishing neither.
 * Out-of-order values start a new context at a nondecreasing sequence number.
 */
void dma_fence_chain_init(struct dma_fence_chain *chain, struct dma_fence *prev,
                          struct dma_fence *fence, u64 seqno)
{
    u64 context;
    spin_lock_init(&chain->lock);
    spin_lock_init(&chain->links);
    INIT_LIST_HEAD(&chain->pending);
    chain->prev = prev;
    chain->fence = fence;
    chain->prev_seqno = 0;
    if (to_dma_fence_chain(prev) && seqno > prev->seqno) {
        context = prev->context;
        chain->prev_seqno = prev->seqno;
    } else {
        context = dma_fence_context_alloc(1);
        if (to_dma_fence_chain(prev) && prev->seqno > seqno) seqno = prev->seqno;
    }
    dma_fence_init(&chain->base, &dma_fence_chain_ops, &chain->lock, context, seqno);
}
EXPORT_SYMBOL(dma_fence_chain_init);
