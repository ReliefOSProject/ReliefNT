/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DMA_FENCE_H
#define RELIEFNT_LINUX_DMA_FENCE_H
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/spinlock.h>

struct dma_fence;
struct dma_fence_cb;
typedef void (*dma_fence_func_t)(struct dma_fence *, struct dma_fence_cb *);
struct dma_fence_cb {
    struct list_head node;
    dma_fence_func_t func;
};
struct dma_fence_ops {
    bool use_64bit_seqno;
    const char *(*get_driver_name)(struct dma_fence *);
    const char *(*get_timeline_name)(struct dma_fence *);
    bool (*enable_signaling)(struct dma_fence *);
    bool (*signaled)(struct dma_fence *);
    long (*wait)(struct dma_fence *, bool intr, long timeout);
    void (*release)(struct dma_fence *);
    void (*fence_value_str)(struct dma_fence *, char *str, int size);
    void (*timeline_value_str)(struct dma_fence *, char *str, int size);
    void (*set_deadline)(struct dma_fence *, ktime_t deadline);
};
enum dma_fence_flag_bits {
    DMA_FENCE_FLAG_SIGNALED_BIT, DMA_FENCE_FLAG_TIMESTAMP_BIT,
    DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT, DMA_FENCE_FLAG_USER_BITS,
};
struct dma_fence {
    spinlock_t *lock;
    const struct dma_fence_ops *ops;
    struct list_head cb_list;
    ktime_t timestamp;
    u64 context, seqno;
    unsigned long flags;
    struct kref refcount;
    int error;
};

extern const struct dma_fence_ops dma_fence_chain_ops;
static inline bool dma_fence_is_chain(struct dma_fence *f) { return f->ops == &dma_fence_chain_ops; }
extern const struct dma_fence_ops dma_fence_array_ops;
static inline bool dma_fence_is_array(struct dma_fence *f) { return f->ops == &dma_fence_array_ops; }
static inline bool dma_fence_is_container(struct dma_fence *f)
{
    return dma_fence_is_array(f) || dma_fence_is_chain(f);
}
struct dma_fence *dma_fence_get_stub(void);
struct dma_fence *dma_fence_allocate_private_stub(ktime_t timestamp);
u64 dma_fence_context_alloc(unsigned num);
void dma_fence_init(struct dma_fence *fence, const struct dma_fence_ops *ops,
                    spinlock_t *lock, u64 context, u64 seqno);
void dma_fence_release(struct kref *ref);
static inline struct dma_fence *dma_fence_get(struct dma_fence *f)
{
    if (f) kref_get(&f->refcount);
    return f;
}
static inline void dma_fence_put(struct dma_fence *f)
{
    if (f) kref_put(&f->refcount, dma_fence_release);
}
int dma_fence_signal_timestamp_locked(struct dma_fence *fence, ktime_t timestamp);
int dma_fence_signal_timestamp(struct dma_fence *fence, ktime_t timestamp);
int dma_fence_signal_locked(struct dma_fence *fence);
int dma_fence_signal(struct dma_fence *fence);
bool dma_fence_is_signaled_locked(struct dma_fence *fence);
bool dma_fence_is_signaled(struct dma_fence *fence);
void dma_fence_enable_sw_signaling(struct dma_fence *fence);
int dma_fence_add_callback(struct dma_fence *fence, struct dma_fence_cb *cb, dma_fence_func_t fn);
bool dma_fence_remove_callback(struct dma_fence *fence, struct dma_fence_cb *cb);
int dma_fence_get_status(struct dma_fence *fence);
long dma_fence_default_wait(struct dma_fence *fence, bool intr, long timeout);
long dma_fence_wait_timeout(struct dma_fence *fence, bool intr, long timeout);
long dma_fence_wait_any_timeout(struct dma_fence **fences, u32 count, bool intr,
                                long timeout, u32 *idx);
void dma_fence_set_deadline(struct dma_fence *fence, ktime_t deadline);

static inline long dma_fence_wait(struct dma_fence *fence, bool intr)
{
    long ret = dma_fence_wait_timeout(fence, intr, __LONG_MAX__);
    return ret < 0 ? ret : 0;
}
static inline int dma_fence_get_status_locked(struct dma_fence *f)
{
    if (!dma_fence_is_signaled_locked(f)) return 0;
    return f->error ? f->error : 1;
}
static inline void dma_fence_set_error(struct dma_fence *f, int error)
{
    f->error = error;
}
static inline ktime_t dma_fence_timestamp(struct dma_fence *f)
{
    return (__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE) &
            (1ul << DMA_FENCE_FLAG_TIMESTAMP_BIT)) ? f->timestamp : 0;
}
static inline bool dma_fence_is_later(struct dma_fence *a, struct dma_fence *b)
{
    if (a->context != b->context) return false;
    return a->ops->use_64bit_seqno ? a->seqno > b->seqno : (s32)(a->seqno - b->seqno) > 0;
}
static inline bool dma_fence_is_later_or_same(struct dma_fence *a, struct dma_fence *b)
{
    return a->context == b->context && (a->seqno == b->seqno || dma_fence_is_later(a, b));
}
#endif
