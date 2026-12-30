/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_drv.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_vram_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/ttm/ttm_range_manager.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/module.h>

static void vram_placement(struct drm_gem_vram_object *gbo, unsigned long flags)
{
    u32 policy = (flags & DRM_GEM_VRAM_PL_FLAG_TOPDOWN) ? TTM_PL_FLAG_TOPDOWN : 0;
    unsigned int n = 0;
    if (flags & DRM_GEM_VRAM_PL_FLAG_VRAM)
        gbo->placements[n++] = (struct ttm_place){ .mem_type = TTM_PL_VRAM, .flags = policy };
    if (!n || (flags & DRM_GEM_VRAM_PL_FLAG_SYSTEM))
        gbo->placements[n++] = (struct ttm_place){ .mem_type = TTM_PL_SYSTEM, .flags = policy };
    gbo->placement = (struct ttm_placement){ .placement = gbo->placements, .num_placement = n };
}

static int pin_locked(struct drm_gem_vram_object *gbo, unsigned long flags)
{
    if (!gbo->bo.pin_count) {
        if (flags) vram_placement(gbo, flags);
        struct ttm_operation_ctx ctx = {0};
        int rc = ttm_bo_validate(&gbo->bo, &gbo->placement, &ctx);
        if (rc) return rc;
    }
    ttm_bo_pin(&gbo->bo);
    return 0;
}

int drm_gem_vram_pin(struct drm_gem_vram_object *gbo, unsigned long flags)
{
    int rc = ttm_bo_reserve(&gbo->bo, true, false, NULL);
    if (rc) return rc;
    rc = pin_locked(gbo, flags);
    ttm_bo_unreserve(&gbo->bo);
    return rc;
}
EXPORT_SYMBOL(drm_gem_vram_pin);

int drm_gem_vram_unpin(struct drm_gem_vram_object *gbo)
{
    int rc = ttm_bo_reserve(&gbo->bo, false, false, NULL);
    if (rc) return rc;
    ttm_bo_unpin(&gbo->bo);
    ttm_bo_unreserve(&gbo->bo);
    return 0;
}
EXPORT_SYMBOL(drm_gem_vram_unpin);

s64 drm_gem_vram_offset(struct drm_gem_vram_object *gbo)
{
    if (!gbo->bo.pin_count || !gbo->bo.resource) return -ENODEV;
    return PFN_PHYS(gbo->bo.resource->start);
}
EXPORT_SYMBOL(drm_gem_vram_offset);

int drm_gem_vram_vmap(struct drm_gem_vram_object *gbo, struct iosys_map *map)
{
    if (!gbo->vmap_use_count) {
        int rc = ttm_bo_vmap(&gbo->bo, &gbo->map);
        if (rc) return rc;
    }
    ++gbo->vmap_use_count;
    *map = gbo->map;
    return 0;
}
EXPORT_SYMBOL(drm_gem_vram_vmap);

void drm_gem_vram_vunmap(struct drm_gem_vram_object *gbo, struct iosys_map *map)
{
    if (!gbo->vmap_use_count) return;
    if (!--gbo->vmap_use_count) ttm_bo_vunmap(&gbo->bo, &gbo->map);
    if (map != &gbo->map) iosys_map_clear(map);
}
EXPORT_SYMBOL(drm_gem_vram_vunmap);

static int vram_pin(struct drm_gem_object *obj)
{
    return pin_locked(drm_gem_vram_of_gem(obj), 0);
}

static void vram_unpin(struct drm_gem_object *obj)
{
    ttm_bo_unpin(drm_gem_ttm_of_gem(obj));
}

static int vram_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    return drm_gem_vram_vmap(drm_gem_vram_of_gem(obj), map);
}

static void vram_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    drm_gem_vram_vunmap(drm_gem_vram_of_gem(obj), map);
}

static void vram_free(struct drm_gem_object *obj)
{
    ttm_bo_put(drm_gem_ttm_of_gem(obj));
}

static const struct drm_gem_object_funcs vram_object_funcs = {
    .free = vram_free, .pin = vram_pin, .unpin = vram_unpin,
    .vmap = vram_vmap, .vunmap = vram_vunmap, .mmap = drm_gem_ttm_mmap,
};

static void vram_destroy(struct ttm_buffer_object *bo)
{
    drm_gem_object_release(&bo->base);
    kfree(drm_gem_vram_of_bo(bo));
}

/** @brief Create a pageable system-memory object and reserve a GEM mmap offset. */
struct drm_gem_vram_object *drm_gem_vram_create(struct drm_device *dev, size_t size,
                                                unsigned long pg_align)
{
    if (!dev->vram_mm || !size || pg_align > UINT32_MAX) return ERR_PTR(-EINVAL);
    struct drm_gem_vram_object *gbo;
    if (dev->driver->gem_create_object) {
        struct drm_gem_object *obj = dev->driver->gem_create_object(dev, size);
        if (IS_ERR(obj)) return ERR_PTR(PTR_ERR(obj));
        if (!obj) return ERR_PTR(-ENOMEM);
        gbo = drm_gem_vram_of_gem(obj);
    } else {
        gbo = kzalloc(sizeof(*gbo), GFP_KERNEL);
    }
    if (!gbo) return ERR_PTR(-ENOMEM);
    struct drm_gem_object *gem = &gbo->bo.base;
    if (!gem->funcs) gem->funcs = &vram_object_funcs;
    int rc = drm_gem_object_init(dev, gem, size);
    if (rc) {
        kfree(gbo);
        return ERR_PTR(rc);
    }
    vram_placement(gbo, DRM_GEM_VRAM_PL_FLAG_SYSTEM);
    rc = ttm_bo_init_validate(&dev->vram_mm->bdev, &gbo->bo, ttm_bo_type_device,
                              &gbo->placement, pg_align, false, NULL, NULL, vram_destroy);
    return rc ? ERR_PTR(rc) : gbo;
}
EXPORT_SYMBOL(drm_gem_vram_create);

void drm_gem_vram_put(struct drm_gem_vram_object *gbo)
{
    drm_gem_object_put(&gbo->bo.base);
}
EXPORT_SYMBOL(drm_gem_vram_put);

int drm_gem_vram_fill_create_dumb(struct drm_file *file, struct drm_device *dev,
                                  unsigned long pg_align, unsigned long pitch_align,
                                  struct drm_mode_create_dumb *args)
{
    u64 pitch = (u64)args->width * (((u64)args->bpp + 7) / 8);
    if (pitch_align) {
        if (pitch_align > UINT32_MAX || (pitch_align & (pitch_align - 1))) return -EINVAL;
        pitch = (pitch + pitch_align - 1) & ~(pitch_align - 1);
    }
    if (!pitch || pitch > UINT32_MAX || !args->height || pitch * args->height > UINT32_MAX)
        return -EINVAL;
    size_t size = PAGE_ALIGN(pitch * args->height);
    struct drm_gem_vram_object *gbo = drm_gem_vram_create(dev, size, pg_align);
    if (IS_ERR(gbo)) return PTR_ERR(gbo);
    int rc = drm_gem_handle_create(file, &gbo->bo.base, &args->handle);
    drm_gem_vram_put(gbo);
    if (!rc) {
        args->pitch = pitch;
        args->size = size;
    }
    return rc;
}
EXPORT_SYMBOL(drm_gem_vram_fill_create_dumb);

int drm_gem_vram_driver_dumb_create(struct drm_file *file, struct drm_device *dev,
                                    struct drm_mode_create_dumb *args)
{
    return drm_gem_vram_fill_create_dumb(file, dev, 0, 0, args);
}
EXPORT_SYMBOL(drm_gem_vram_driver_dumb_create);

static void unpin_planes(struct drm_framebuffer *fb, unsigned int count)
{
    while (count) drm_gem_vram_unpin(drm_gem_vram_of_gem(fb->obj[--count]));
}

int drm_gem_vram_plane_helper_prepare_fb(struct drm_plane *plane, struct drm_plane_state *state)
{
    struct drm_framebuffer *fb = state->fb;
    if (!fb) return 0;
    int ret = 0;
    unsigned int pinned = 0;
    while (pinned < fb->format->num_planes) {
        struct drm_gem_object *obj = fb->obj[pinned];
        if (!obj || obj->dev != plane->dev || obj->import_attach) {
            ret = -EINVAL;
            break;
        }
        struct drm_gem_vram_object *gbo = drm_gem_vram_of_gem(obj);
        ret = drm_gem_vram_pin(gbo, DRM_GEM_VRAM_PL_FLAG_VRAM);
        if (ret) break;
        ++pinned;
        if (gbo->bo.resource->mem_type != TTM_PL_VRAM) {
            ret = -EBUSY;
            break;
        }
    }
    if (!ret) ret = drm_gem_plane_helper_prepare_fb(plane, state);
    if (ret) unpin_planes(fb, pinned);
    return ret;
}
EXPORT_SYMBOL(drm_gem_vram_plane_helper_prepare_fb);

void drm_gem_vram_plane_helper_cleanup_fb(struct drm_plane *plane, struct drm_plane_state *state)
{
    (void)plane;
    if (state->fb) unpin_planes(state->fb, state->fb->format->num_planes);
}
EXPORT_SYMBOL(drm_gem_vram_plane_helper_cleanup_fb);

int drm_gem_vram_simple_display_pipe_prepare_fb(struct drm_simple_display_pipe *pipe,
                                                struct drm_plane_state *state)
{
    return drm_gem_vram_plane_helper_prepare_fb(&pipe->plane, state);
}
EXPORT_SYMBOL(drm_gem_vram_simple_display_pipe_prepare_fb);

void drm_gem_vram_simple_display_pipe_cleanup_fb(struct drm_simple_display_pipe *pipe,
                                                 struct drm_plane_state *state)
{
    drm_gem_vram_plane_helper_cleanup_fb(&pipe->plane, state);
}
EXPORT_SYMBOL(drm_gem_vram_simple_display_pipe_cleanup_fb);

static void vram_evict_flags(struct ttm_buffer_object *bo, struct ttm_placement *target)
{
    struct drm_gem_vram_object *gbo = drm_gem_vram_of_bo(bo);
    vram_placement(gbo, DRM_GEM_VRAM_PL_FLAG_SYSTEM);
    *target = gbo->placement;
}

static int vram_move(struct ttm_buffer_object *bo, bool evict, struct ttm_operation_ctx *ctx,
                     struct ttm_resource *dest, struct ttm_place *hop)
{
    (void)evict;
    if (!bo->resource && dest->mem_type == TTM_PL_SYSTEM) {
        ttm_bo_move_null(bo, dest);
        return 0;
    }
    if (!bo->resource && hop) {
        *hop = (struct ttm_place){ .mem_type = TTM_PL_SYSTEM, .flags = TTM_PL_FLAG_TEMPORARY };
        return -EMULTIHOP;
    }
    if (drm_gem_vram_of_bo(bo)->vmap_use_count) return -EBUSY;
    return ttm_bo_move_memcpy(bo, ctx, dest);
}

static int vram_io_reserve(struct ttm_device *bdev, struct ttm_resource *res)
{
    if (res->mem_type == TTM_PL_SYSTEM) return 0;
    if (res->mem_type != TTM_PL_VRAM) return -EINVAL;
    struct drm_vram_mm *mm = drm_vram_mm_of_bdev(bdev);
    res->bus.offset = mm->vram_base + PFN_PHYS(res->start);
    res->bus.is_iomem = true;
    res->bus.caching = ttm_write_combined;
    return 0;
}

static const struct ttm_device_funcs vram_funcs = {
    .move = vram_move, .evict_flags = vram_evict_flags,
    .eviction_valuable = ttm_bo_eviction_valuable, .io_mem_reserve = vram_io_reserve,
};

static void vram_mm_release(struct drm_device *dev, void *data)
{
    struct drm_vram_mm *mm = data;
    flush_workqueue(mm->bdev.wq);
    ttm_range_man_fini(&mm->bdev, TTM_PL_VRAM);
    ttm_device_fini(&mm->bdev);
    dev->vram_mm = NULL;
}

int drmm_vram_helper_init(struct drm_device *dev, u64 vram_base, size_t vram_size)
{
    if (dev->vram_mm || !vram_size || !vram_base || (vram_base & ~PAGE_MASK) ||
        vram_base > UINT64_MAX - vram_size) return -EINVAL;
    struct drm_vram_mm *mm = drmm_kzalloc(dev, sizeof(*mm), GFP_KERNEL);
    if (!mm) return -ENOMEM;
    mm->vram_base = vram_base;
    mm->vram_size = vram_size;
    int rc = ttm_device_init(&mm->bdev, &vram_funcs, dev->dev, dev->anon_inode->i_mapping,
                             dev->vma_offset_manager, false, false);
    if (rc) return rc;
    rc = ttm_range_man_init(&mm->bdev, TTM_PL_VRAM, false, PFN_DOWN(vram_size));
    if (rc) {
        ttm_device_fini(&mm->bdev);
        return rc;
    }
    dev->vram_mm = mm;
    return drmm_add_action_or_reset(dev, vram_mm_release, mm);
}
EXPORT_SYMBOL(drmm_vram_helper_init);

enum drm_mode_status drm_vram_helper_mode_valid(struct drm_device *dev,
                                                 const struct drm_display_mode *mode)
{
    if (!dev->vram_mm) return MODE_BAD;
    u64 scanout = (u64)mode->hdisplay * mode->vdisplay * 4;
    return PFN_UP(scanout) > PFN_DOWN(dev->vram_mm->vram_size / 2) ? MODE_MEM : MODE_OK;
}
EXPORT_SYMBOL(drm_vram_helper_mode_valid);

MODULE_LICENSE("Apache-2.0");
