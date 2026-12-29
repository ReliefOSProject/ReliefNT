/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/dma_resv.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>

struct dma_resv_entry {
    struct dma_fence *fence;
    enum dma_resv_usage usage;
    bool imported;
};

void dma_resv_init(struct dma_resv *obj)
{
    *obj = (struct dma_resv){0};
}
EXPORT_SYMBOL(dma_resv_init);

void dma_resv_fini(struct dma_resv *obj)
{
    for (unsigned i = 0; i < obj->count; ++i)
        dma_fence_put(obj->entries[i].fence);
    kfree(obj->entries);
    dma_resv_init(obj);
}
EXPORT_SYMBOL(dma_resv_fini);

int dma_resv_reserve_fences(struct dma_resv *obj, unsigned num)
{
    unsigned live = 0;
    for (unsigned i = 0; i < obj->count; ++i) {
        struct dma_resv_entry entry = obj->entries[i];
        if (dma_fence_is_signaled(entry.fence))
            dma_fence_put(entry.fence);
        else
            obj->entries[live++] = entry;
    }
    obj->count = live;
    if (num <= obj->capacity - live) return 0;
    if (num > UINT32_MAX - live) return -ENOMEM;
    unsigned size = live + num;
    if (obj->capacity < UINT32_MAX / 2 && 2 * obj->capacity > size)
        size = 2 * obj->capacity;
    struct dma_resv_entry *entries = kmalloc_array(size, sizeof(*entries), GFP_KERNEL);
    if (!entries) return -ENOMEM;
    if (live) __builtin_memcpy(entries, obj->entries, live * sizeof(*entries));
    kfree(obj->entries);
    obj->entries = entries;
    obj->capacity = size;
    return 0;
}
EXPORT_SYMBOL(dma_resv_reserve_fences);

/* Allocation is deliberately confined to reserve_fences before submission.
 * A newer fence on an ordered timeline subsumes an older, weaker dependency. */
static void add_fence(struct dma_resv *obj, struct dma_fence *fence,
                      enum dma_resv_usage usage, bool imported)
{
    for (unsigned i = 0; i < obj->count; ++i) {
        struct dma_resv_entry *entry = &obj->entries[i];
        if (entry->fence == fence) {
            if (usage < entry->usage) entry->usage = usage;
            entry->imported |= imported;
            return;
        }
        if (usage <= entry->usage && dma_fence_is_later(fence, entry->fence)) {
            struct dma_fence *old = entry->fence;
            *entry = (struct dma_resv_entry){dma_fence_get(fence), usage, imported || entry->imported};
            dma_fence_put(old);
            return;
        }
    }
    if (obj->count < obj->capacity)
        obj->entries[obj->count++] = (struct dma_resv_entry){dma_fence_get(fence), usage, imported};
}

void dma_resv_add_fence(struct dma_resv *obj, struct dma_fence *fence, enum dma_resv_usage usage)
{
    add_fence(obj, fence, usage, obj->attachments != 0);
}
EXPORT_SYMBOL(dma_resv_add_fence);

/** @brief Install an entire sync_file snapshot or leave live dependencies unchanged. */
int dma_resv_import_fences(struct dma_resv *obj, struct dma_fence *const *fences,
                           unsigned int count, enum dma_resv_usage usage)
{
    int ret = dma_resv_reserve_fences(obj, count);
    if (ret) return ret;
    for (unsigned i = 0; i < count; ++i)
        add_fence(obj, fences[i], usage, true);
    return 0;
}
EXPORT_SYMBOL(dma_resv_import_fences);

int dma_resv_get_fences(struct dma_resv *obj, enum dma_resv_usage usage,
                        unsigned *count, struct dma_fence ***fences)
{
    *count = 0;
    *fences = NULL;
    if (!obj->count) return 0;
    struct dma_fence **snapshot = kmalloc_array(obj->count, sizeof(*snapshot), GFP_KERNEL);
    if (!snapshot) return -ENOMEM;
    for (unsigned i = 0; i < obj->count; ++i) {
        const struct dma_resv_entry *entry = &obj->entries[i];
        if (entry->usage <= usage && !dma_fence_is_signaled(entry->fence))
            snapshot[(*count)++] = dma_fence_get(entry->fence);
    }
    if (*count) *fences = snapshot;
    else kfree(snapshot);
    return 0;
}
EXPORT_SYMBOL(dma_resv_get_fences);

static bool test_signaled(struct dma_resv *obj, enum dma_resv_usage usage, bool imports_only)
{
    for (unsigned i = 0; i < obj->count; ++i) {
        const struct dma_resv_entry *entry = &obj->entries[i];
        if (imports_only && !entry->imported) continue;
        if (entry->usage <= usage && !dma_fence_is_signaled(entry->fence)) return false;
    }
    return true;
}

bool dma_resv_test_signaled(struct dma_resv *obj, enum dma_resv_usage usage)
{
    return test_signaled(obj, usage, false);
}
EXPORT_SYMBOL(dma_resv_test_signaled);

/** @brief Check dependencies outside the ordering guarantees of the native queue. */
bool dma_resv_imports_signaled(struct dma_resv *obj, enum dma_resv_usage usage)
{
    return test_signaled(obj, usage, obj->attachments == 0);
}
EXPORT_SYMBOL(dma_resv_imports_signaled);
