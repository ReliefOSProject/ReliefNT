/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DMA_RESV_H
#define _LINUX_DMA_RESV_H
#include <linux/dma-fence.h>
#include <linux/rcupdate.h>
#include <linux/ww_mutex.h>

enum dma_resv_usage {
    DMA_RESV_USAGE_KERNEL, DMA_RESV_USAGE_WRITE, DMA_RESV_USAGE_READ, DMA_RESV_USAGE_BOOKKEEP,
};

static inline enum dma_resv_usage dma_resv_usage_rw(bool write)
{
    return write ? DMA_RESV_USAGE_READ : DMA_RESV_USAGE_WRITE;
}

struct dma_resv_list;
struct dma_resv {
    struct ww_mutex lock;
    struct dma_resv_list __rcu *fences;
};
extern struct ww_class reservation_ww_class;

/* An unlocked iterator pins its current fence. A locked iterator borrows
 * the fence from the list protected by the caller's reservation lock. */
struct dma_resv_iter {
    struct dma_resv *obj;
    enum dma_resv_usage usage;
    struct dma_fence *fence;
    enum dma_resv_usage fence_usage;
    unsigned int index;
    struct dma_resv_list *fences;
    unsigned int num_fences;
    bool is_restarted;
};

struct dma_fence *dma_resv_iter_first_unlocked(struct dma_resv_iter *cursor);
struct dma_fence *dma_resv_iter_next_unlocked(struct dma_resv_iter *cursor);
struct dma_fence *dma_resv_iter_first(struct dma_resv_iter *cursor);
struct dma_fence *dma_resv_iter_next(struct dma_resv_iter *cursor);

static inline void dma_resv_iter_begin(struct dma_resv_iter *it, struct dma_resv *obj,
                                       enum dma_resv_usage usage)
{
    *it = (struct dma_resv_iter){.obj = obj, .usage = usage};
}
static inline void dma_resv_iter_end(struct dma_resv_iter *it)
{
    dma_fence_put(it->fence);
    it->fence = NULL;
}
static inline enum dma_resv_usage dma_resv_iter_usage(struct dma_resv_iter *it)
{
    return it->fence_usage;
}
static inline bool dma_resv_iter_is_restarted(struct dma_resv_iter *it)
{
    return it->is_restarted;
}
#define dma_resv_for_each_fence_unlocked(it, f) \
    for ((f) = dma_resv_iter_first_unlocked(it); (f); (f) = dma_resv_iter_next_unlocked(it))
#define dma_resv_for_each_fence(it, obj, usage, f) \
    for (dma_resv_iter_begin(it, obj, usage), (f) = dma_resv_iter_first(it); \
         (f); (f) = dma_resv_iter_next(it))

static inline int dma_resv_lock(struct dma_resv *obj, struct ww_acquire_ctx *ctx)
{
    return ww_mutex_lock(&obj->lock, ctx);
}
static inline int dma_resv_lock_interruptible(struct dma_resv *obj, struct ww_acquire_ctx *ctx)
{
    return ww_mutex_lock_interruptible(&obj->lock, ctx);
}
static inline void dma_resv_lock_slow(struct dma_resv *obj, struct ww_acquire_ctx *ctx)
{
    ww_mutex_lock_slow(&obj->lock, ctx);
}
static inline int dma_resv_lock_slow_interruptible(struct dma_resv *obj, struct ww_acquire_ctx *ctx)
{
    return ww_mutex_lock_slow_interruptible(&obj->lock, ctx);
}
static inline bool dma_resv_trylock(struct dma_resv *obj)
{
    return ww_mutex_trylock(&obj->lock, NULL);
}
static inline bool dma_resv_is_locked(struct dma_resv *obj)
{
    return ww_mutex_is_locked(&obj->lock);
}
static inline struct ww_acquire_ctx *dma_resv_locking_ctx(struct dma_resv *obj)
{
    return obj->lock.ctx;
}
static inline void dma_resv_unlock(struct dma_resv *obj) { ww_mutex_unlock(&obj->lock); }

void dma_resv_init(struct dma_resv *obj);
void dma_resv_fini(struct dma_resv *obj);
int dma_resv_reserve_fences(struct dma_resv *obj, unsigned int num_fences);
void dma_resv_add_fence(struct dma_resv *obj, struct dma_fence *fence, enum dma_resv_usage usage);
void dma_resv_replace_fences(struct dma_resv *obj, u64 context, struct dma_fence *replacement,
                             enum dma_resv_usage usage);
int dma_resv_get_singleton(struct dma_resv *obj, enum dma_resv_usage usage, struct dma_fence **fence);
int dma_resv_get_fences(struct dma_resv *obj, enum dma_resv_usage usage,
                        unsigned int *num_fences, struct dma_fence ***fences);
int dma_resv_copy_fences(struct dma_resv *dst, struct dma_resv *src);
bool dma_resv_test_signaled(struct dma_resv *obj, enum dma_resv_usage usage);
long dma_resv_wait_timeout(struct dma_resv *obj, enum dma_resv_usage usage,
                           bool intr, unsigned long timeout);
void dma_resv_set_deadline(struct dma_resv *obj, enum dma_resv_usage usage, ktime_t deadline);
#endif
