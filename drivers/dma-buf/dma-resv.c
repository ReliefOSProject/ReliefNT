/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dma-resv.h>
#include <linux/dma-fence-array.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>

DEFINE_WW_CLASS(reservation_ww_class);
EXPORT_SYMBOL(reservation_ww_class);

struct dma_resv_entry {
    struct dma_fence *fence;
    enum dma_resv_usage usage;
};

/* Writers own the reservation mutex. The short list lock protects an
 * unlocked iterator's reference acquisition against an in-place exchange.
 * RCU keeps the old array valid until every reader has checked its address. */
struct dma_resv_list {
    struct rcu_head rcu;
    spinlock_t lock;
    unsigned int num_fences, max_fences;
    struct dma_resv_entry table[];
};

void dma_resv_init(struct dma_resv *obj)
{
    ww_mutex_init(&obj->lock, &reservation_ww_class);
    RCU_INIT_POINTER(obj->fences, NULL);
}
EXPORT_SYMBOL(dma_resv_init);

static struct dma_resv_list *alloc_list(unsigned int count)
{
    if (!count) return NULL;
    size_t bytes;
    if (__builtin_mul_overflow((size_t)count, sizeof(struct dma_resv_entry), &bytes) ||
        __builtin_add_overflow(bytes, sizeof(struct dma_resv_list), &bytes)) return NULL;
    struct dma_resv_list *list = kmalloc(bytes, GFP_KERNEL);
    if (!list) return NULL;
    spin_lock_init(&list->lock);
    list->num_fences = 0;
    list->max_fences = count;
    return list;
}

static void publish_list(struct dma_resv *obj, struct dma_resv_list *next)
{
    struct dma_resv_list *old = rcu_access_pointer(obj->fences);
    unsigned long flags;
    if (old) spin_lock_irqsave(&old->lock, flags);
    rcu_assign_pointer(obj->fences, next);
    if (!old) return;
    spin_unlock_irqrestore(&old->lock, flags);
    for (unsigned i = 0; i < old->num_fences; ++i)
        dma_fence_put(old->table[i].fence);
    kfree_rcu(old, rcu);
}

void dma_resv_fini(struct dma_resv *obj)
{
    publish_list(obj, NULL);
    ww_mutex_destroy(&obj->lock);
}
EXPORT_SYMBOL(dma_resv_fini);

int dma_resv_reserve_fences(struct dma_resv *obj, unsigned int num)
{
    struct dma_resv_list *old = rcu_access_pointer(obj->fences);
    unsigned int count = old ? old->num_fences : 0;
    if (!num || (old && num <= old->max_fences - count)) return 0;
    if (num > UINT32_MAX - count) return -ENOMEM;
    unsigned int capacity = count + num;
    if (old && old->max_fences < UINT32_MAX / 2 && capacity < 2 * old->max_fences)
        capacity = 2 * old->max_fences;
    if (capacity < 4) capacity = 4;
    struct dma_resv_list *next = alloc_list(capacity);
    if (!next) return -ENOMEM;
    for (unsigned i = 0; i < count; ++i) {
        struct dma_resv_entry entry = old->table[i];
        if (dma_fence_is_signaled(entry.fence)) continue;
        dma_fence_get(entry.fence);
        next->table[next->num_fences++] = entry;
    }
    publish_list(obj, next);
    return 0;
}
EXPORT_SYMBOL(dma_resv_reserve_fences);

static void replace_entry(struct dma_resv_list *list, unsigned int i, struct dma_fence *fence,
                          enum dma_resv_usage usage)
{
    unsigned long flags;
    spin_lock_irqsave(&list->lock, flags);
    struct dma_fence *old = i < list->num_fences ? list->table[i].fence : NULL;
    list->table[i] = (struct dma_resv_entry){dma_fence_get(fence), usage};
    if (!old) ++list->num_fences;
    spin_unlock_irqrestore(&list->lock, flags);
    dma_fence_put(old);
}

void dma_resv_add_fence(struct dma_resv *obj, struct dma_fence *fence, enum dma_resv_usage usage)
{
    struct dma_resv_list *list = rcu_access_pointer(obj->fences);
    if (!list) return;
    for (unsigned i = 0; i < list->num_fences; ++i) {
        struct dma_resv_entry entry = list->table[i];
        if (entry.fence == fence && entry.usage <= usage) return;
        if ((usage <= entry.usage && dma_fence_is_later_or_same(fence, entry.fence)) ||
            dma_fence_is_signaled(entry.fence)) {
            replace_entry(list, i, fence, usage);
            return;
        }
    }
    if (list->num_fences < list->max_fences) replace_entry(list, list->num_fences, fence, usage);
}
EXPORT_SYMBOL(dma_resv_add_fence);

void dma_resv_replace_fences(struct dma_resv *obj, u64 context, struct dma_fence *replacement,
                             enum dma_resv_usage usage)
{
    struct dma_resv_list *list = rcu_access_pointer(obj->fences);
    if (!list) return;
    for (unsigned i = 0; i < list->num_fences; ++i)
        if (list->table[i].fence->context == context) replace_entry(list, i, replacement, usage);
}
EXPORT_SYMBOL(dma_resv_replace_fences);

struct dma_fence *dma_resv_iter_next(struct dma_resv_iter *it)
{
    it->is_restarted = false;
    while (it->fences && it->index < it->fences->num_fences) {
        struct dma_resv_entry entry = it->fences->table[it->index++];
        if (entry.usage > it->usage) continue;
        it->fence_usage = entry.usage;
        return entry.fence;
    }
    return NULL;
}
EXPORT_SYMBOL_GPL(dma_resv_iter_next);

struct dma_fence *dma_resv_iter_first(struct dma_resv_iter *it)
{
    it->index = 0;
    it->fences = rcu_access_pointer(it->obj->fences);
    struct dma_fence *fence = dma_resv_iter_next(it);
    it->is_restarted = true;
    return fence;
}
EXPORT_SYMBOL_GPL(dma_resv_iter_first);

static struct dma_fence *next_live(struct dma_resv_iter *it, bool restart)
{
    dma_resv_iter_end(it);
    it->is_restarted = restart;
    for (;;) {
        unsigned long flags;
        rcu_read_lock();
        struct dma_resv_list *list = rcu_dereference(it->obj->fences);
        if (!list) {
            rcu_read_unlock();
            it->fences = NULL;
            return NULL;
        }
        spin_lock_irqsave(&list->lock, flags);
        if (list != rcu_access_pointer(it->obj->fences)) {
            spin_unlock_irqrestore(&list->lock, flags);
            rcu_read_unlock();
            continue;
        }
        if (restart || list != it->fences) {
            restart = false;
            it->is_restarted = true;
            it->fences = list;
            it->index = 0;
            it->num_fences = list->num_fences;
        }
        while (it->index < it->num_fences) {
            struct dma_resv_entry entry = list->table[it->index++];
            if (entry.usage > it->usage) continue;
            it->fence_usage = entry.usage;
            it->fence = dma_fence_get(entry.fence);
            break;
        }
        spin_unlock_irqrestore(&list->lock, flags);
        rcu_read_unlock();
        if (!it->fence || !dma_fence_is_signaled(it->fence)) return it->fence;
        dma_resv_iter_end(it);
    }
}

struct dma_fence *dma_resv_iter_first_unlocked(struct dma_resv_iter *it)
{
    return next_live(it, true);
}
EXPORT_SYMBOL(dma_resv_iter_first_unlocked);
struct dma_fence *dma_resv_iter_next_unlocked(struct dma_resv_iter *it)
{
    return next_live(it, false);
}
EXPORT_SYMBOL(dma_resv_iter_next_unlocked);

int dma_resv_get_fences(struct dma_resv *obj, enum dma_resv_usage usage,
                        unsigned int *count, struct dma_fence ***out)
{
    struct dma_resv_iter it;
    struct dma_fence *fence;
    *count = 0;
    *out = NULL;
    dma_resv_iter_begin(&it, obj, usage);
    dma_resv_for_each_fence_unlocked(&it, fence) {
        if (dma_resv_iter_is_restarted(&it)) {
            while (*count) dma_fence_put((*out)[--*count]);
            kfree(*out);
            *out = kmalloc_array(it.num_fences, sizeof(**out), GFP_KERNEL);
            if (!*out) {
                dma_resv_iter_end(&it);
                return -ENOMEM;
            }
        }
        (*out)[(*count)++] = dma_fence_get(fence);
    }
    dma_resv_iter_end(&it);
    return 0;
}
EXPORT_SYMBOL_GPL(dma_resv_get_fences);

/** @brief Snapshot the current dependencies as one all-of fence, or NULL if idle. */
int dma_resv_get_singleton(struct dma_resv *obj, enum dma_resv_usage usage, struct dma_fence **fence)
{
    struct dma_fence **items;
    unsigned int count;
    *fence = NULL;
    int ret = dma_resv_get_fences(obj, usage, &count, &items);
    if (ret) return ret;
    if (count <= 1) {
        if (count) *fence = items[0];
        kfree(items);
        return 0;
    }
    struct dma_fence_array *array = dma_fence_array_create(count, items, dma_fence_context_alloc(1), 1, false);
    if (!array) {
        while (count) dma_fence_put(items[--count]);
        kfree(items);
        return -ENOMEM;
    }
    *fence = &array->base;
    return 0;
}
EXPORT_SYMBOL_GPL(dma_resv_get_singleton);

int dma_resv_copy_fences(struct dma_resv *dst, struct dma_resv *src)
{
    struct dma_resv_iter it;
    struct dma_fence *fence;
    struct dma_resv_list *list = NULL;
    dma_resv_iter_begin(&it, src, DMA_RESV_USAGE_BOOKKEEP);
    dma_resv_for_each_fence_unlocked(&it, fence) {
        if (dma_resv_iter_is_restarted(&it)) {
            if (list) {
                while (list->num_fences) dma_fence_put(list->table[--list->num_fences].fence);
                kfree(list);
            }
            list = alloc_list(it.num_fences);
            if (!list) {
                dma_resv_iter_end(&it);
                return -ENOMEM;
            }
        }
        list->table[list->num_fences++] = (struct dma_resv_entry){
            dma_fence_get(fence), dma_resv_iter_usage(&it),
        };
    }
    dma_resv_iter_end(&it);
    publish_list(dst, list);
    return 0;
}
EXPORT_SYMBOL(dma_resv_copy_fences);

bool dma_resv_test_signaled(struct dma_resv *obj, enum dma_resv_usage usage)
{
    struct dma_resv_iter it;
    dma_resv_iter_begin(&it, obj, usage);
    bool ready = !dma_resv_iter_first_unlocked(&it);
    dma_resv_iter_end(&it);
    return ready;
}
EXPORT_SYMBOL_GPL(dma_resv_test_signaled);

long dma_resv_wait_timeout(struct dma_resv *obj, enum dma_resv_usage usage,
                           bool intr, unsigned long timeout)
{
    struct dma_resv_iter it;
    struct dma_fence *fence;
    long left = timeout ? (long)timeout : 1;
    dma_resv_iter_begin(&it, obj, usage);
    dma_resv_for_each_fence_unlocked(&it, fence) {
        left = dma_fence_wait_timeout(fence, intr, left);
        if (left <= 0) break;
    }
    dma_resv_iter_end(&it);
    return left;
}
EXPORT_SYMBOL_GPL(dma_resv_wait_timeout);

void dma_resv_set_deadline(struct dma_resv *obj, enum dma_resv_usage usage, ktime_t deadline)
{
    struct dma_resv_iter it;
    struct dma_fence *fence;
    dma_resv_iter_begin(&it, obj, usage);
    dma_resv_for_each_fence_unlocked(&it, fence)
        dma_fence_set_deadline(fence, deadline);
    dma_resv_iter_end(&it);
}
EXPORT_SYMBOL_GPL(dma_resv_set_deadline);
