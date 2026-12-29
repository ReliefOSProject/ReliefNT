/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/slab.h>
#include <linux/dma-buf.h>
#include <linux/spinlock.h>
#include <reliefnt/sched.h>

/* vmwgfx reserves handles >= 0x01000000 for its resource namespace. */
#define GEM_HANDLE_MAX 0x00ffffffu
struct drm_gem_handle {
    struct drm_gem_handle *next;
    struct drm_gem_object *obj;
    uint32_t handle;
};

static DEFINE_SPINLOCK(handle_lock);

/** @brief Repeated PRIME imports reuse the existing per-file GEM handle.
 * Search by the canonical DMA-BUF before allocating a second attachment.
 */
bool drm_gem_find_dma_buf(struct drm_file *file, struct dma_buf *buf, uint32_t *handle)
{
    unsigned long flags;
    spin_lock_irqsave(&handle_lock, flags);
    for (struct drm_gem_handle *entry = file->bo_handles; entry; entry = entry->next) {
        struct drm_gem_object *obj = entry->obj;
        if (obj->dma_buf == buf || (obj->import_attach && obj->import_attach->dmabuf == buf)) {
            *handle = entry->handle;
            spin_unlock_irqrestore(&handle_lock, flags);
            return true;
        }
    }
    spin_unlock_irqrestore(&handle_lock, flags);
    return false;
}

void drm_gem_private_object_init(struct drm_device *dev, struct drm_gem_object *obj, size_t size)
{
    obj->dev = dev;
    obj->size = size;
    dma_resv_init(&obj->_resv);
    if (!obj->resv) obj->resv = &obj->_resv;
    kref_init(&obj->refcount);
    obj->handle_count = 0;
}

void drm_gem_object_get(struct drm_gem_object *obj)
{
    if (obj)
        kref_get(&obj->refcount);
}

static void drm_gem_object_free(struct kref *ref)
{
    struct drm_gem_object *obj = container_of(ref, struct drm_gem_object, refcount);
    dma_resv_fini(&obj->_resv);
    obj->funcs->free(obj);
}

void drm_gem_object_put(struct drm_gem_object *obj)
{
    if (obj)
        kref_put(&obj->refcount, drm_gem_object_free);
}

static struct drm_gem_handle **find_handle(struct drm_file *file, uint32_t id)
{
    struct drm_gem_handle **link = &file->bo_handles;
    while (*link && (*link)->handle != id)
        link = &(*link)->next;
    return link;
}

struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, uint32_t handle)
{
    if (!file || !handle || handle > GEM_HANDLE_MAX)
        return NULL;
    uint64_t flags;
    spin_lock_irqsave(&handle_lock, flags);
    struct drm_gem_handle *entry = *find_handle(file, handle);
    struct drm_gem_object *obj = entry ? entry->obj : NULL;
    drm_gem_object_get(obj);
    spin_unlock_irqrestore(&handle_lock, flags);
    return obj;
}

static uint32_t allocate_id(struct drm_file *file)
{
    uint32_t id = file->next_bo_handle;
    if (!id || id > GEM_HANDLE_MAX)
        id = 1;
    uint32_t first = id;
    do {
        if (!*find_handle(file, id)) {
            file->next_bo_handle = id == GEM_HANDLE_MAX ? 1 : id + 1;
            return id;
        }
        id = id == GEM_HANDLE_MAX ? 1 : id + 1;
    } while (id != first);
    return 0;
}

/* The execution owner serializes operations on an OFD. Driver callbacks
 * may allocate, sleep or take GEM references, so never call them locked. */
static void drop_handle(struct drm_gem_object *obj)
{
    uint64_t flags;
    spin_lock_irqsave(&handle_lock, flags);
    bool last = !--obj->handle_count;
    spin_unlock_irqrestore(&handle_lock, flags);
    if (last)
        drm_gem_object_put(obj);
}

static int add_handle(struct drm_file *file, struct drm_gem_object *obj,
                      uint32_t *handle, bool *created)
{
    if (!file || !obj || !obj->dev || obj->dev != file->device || !handle ||
        !obj->funcs || !obj->funcs->free)
        return -EINVAL;
    uint64_t flags;
    if (created) {
        /* PRIME FD_TO_HANDLE must reuse an existing handle, even under
         * memory pressure. GETFB and GETFB2 always allocate a fresh ID. */
        spin_lock_irqsave(&handle_lock, flags);
        for (struct drm_gem_handle *old = file->bo_handles; old; old = old->next) {
            if (old->obj == obj) {
                *handle = old->handle;
                *created = false;
                spin_unlock_irqrestore(&handle_lock, flags);
                return 0;
            }
        }
        spin_unlock_irqrestore(&handle_lock, flags);
    }
    struct drm_gem_handle *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry)
        return -ENOMEM;
    spin_lock_irqsave(&handle_lock, flags);
    uint32_t id = allocate_id(file);
    if (!id || obj->handle_count == UINT32_MAX) {
        spin_unlock_irqrestore(&handle_lock, flags);
        kfree(entry);
        return -ENOSPC;
    }
    if (!obj->handle_count++)
        drm_gem_object_get(obj);
    *entry = (struct drm_gem_handle){.handle = id, .next = file->bo_handles};
    file->bo_handles = entry;
    spin_unlock_irqrestore(&handle_lock, flags);

    /* The ID is reserved but invisible to lookup until open succeeds. */
    int ret = obj->funcs->open ? obj->funcs->open(obj, file) : 0;
    spin_lock_irqsave(&handle_lock, flags);
    if (ret)
        *find_handle(file, id) = entry->next;
    else
        entry->obj = obj;
    spin_unlock_irqrestore(&handle_lock, flags);
    if (ret) {
        drop_handle(obj);
        kfree(entry);
        return ret;
    }
    *handle = id;
    if (created)
        *created = true;
    return 0;
}

int drm_gem_handle_create(struct drm_file *file, struct drm_gem_object *obj, uint32_t *handle)
{
    return add_handle(file, obj, handle, NULL);
}

int drm_gem_handle_import(struct drm_file *file, struct drm_gem_object *obj,
                          uint32_t *handle, bool *created)
{
    return created ? add_handle(file, obj, handle, created) : -EINVAL;
}

static void close_handle(struct drm_file *file, struct drm_gem_handle *entry)
{
    struct drm_gem_object *obj = entry->obj;
    if (obj->funcs->close)
        obj->funcs->close(obj, file);
    drop_handle(obj);
    kfree(entry);
}

int drm_gem_handle_delete(struct drm_file *file, uint32_t handle)
{
    if (!file || !handle || handle > GEM_HANDLE_MAX)
        return -EINVAL;
    uint64_t flags;
    spin_lock_irqsave(&handle_lock, flags);
    struct drm_gem_handle **link = find_handle(file, handle);
    struct drm_gem_handle *entry = *link;
    if (!entry || !entry->obj) {
        spin_unlock_irqrestore(&handle_lock, flags);
        return -EINVAL;
    }
    *link = entry->next;
    spin_unlock_irqrestore(&handle_lock, flags);
    close_handle(file, entry);
    return 0;
}

void drm_gem_release(struct drm_file *file)
{
    uint64_t flags;
    spin_lock_irqsave(&handle_lock, flags);
    struct drm_gem_handle *handles = file->bo_handles;
    file->bo_handles = NULL;
    spin_unlock_irqrestore(&handle_lock, flags);
    while (handles) {
        struct drm_gem_handle *next = handles->next;
        close_handle(file, handles);
        handles = next;
    }
}

int drm_file_mmap_bo(struct task_file *task_file, uint64_t offset, uint64_t length,
                     struct drm_gem_object **bo_out, uint64_t *bo_offset_out)
{
    struct drm_file *file = task_file ? task_file->drm_file : NULL;
    if (!file || !bo_out || !bo_offset_out || !length || (offset & 4095) ||
        offset > (uint64_t)INT64_MAX || length > UINT64_MAX - offset)
        return -EINVAL;
    uint64_t flags;
    spin_lock_irqsave(&handle_lock, flags);
    for (struct drm_gem_handle *entry = file->bo_handles; entry; entry = entry->next) {
        struct drm_gem_object *obj = entry->obj;
        uint64_t base = drm_bo_offset(obj);
        if (!base || offset < base)
            continue;
        uint64_t delta = offset - base;
        if (delta > obj->size || length > obj->size - delta)
            continue;
        drm_gem_object_get(obj);
        *bo_out = obj;
        *bo_offset_out = delta;
        spin_unlock_irqrestore(&handle_lock, flags);
        return 0;
    }
    spin_unlock_irqrestore(&handle_lock, flags);
    return -EINVAL;
}

int drm_gem_map_offset(struct drm_file *file, uint32_t handle, uint64_t *offset_out)
{
    struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);
    if (!obj)
        return -EINVAL;
    *offset_out = drm_bo_offset(obj);
    drm_gem_object_put(obj);
    return *offset_out ? 0 : -EINVAL;
}
