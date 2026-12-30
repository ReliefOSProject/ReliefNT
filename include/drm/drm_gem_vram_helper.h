/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_GEM_VRAM_HELPER_H
#define DRM_GEM_VRAM_HELPER_H
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_modes.h>

struct drm_simple_display_pipe;
struct drm_mode_create_dumb;
struct drm_plane;
struct drm_plane_state;
#define DRM_GEM_VRAM_PL_FLAG_SYSTEM  (1UL << 0)
#define DRM_GEM_VRAM_PL_FLAG_VRAM    (1UL << 1)
#define DRM_GEM_VRAM_PL_FLAG_TOPDOWN (1UL << 2)

struct drm_gem_vram_object {
    struct ttm_buffer_object bo;
    struct iosys_map map;
    unsigned int vmap_use_count;
    struct ttm_placement placement;
    struct ttm_place placements[2];
};

struct drm_vram_mm {
    u64 vram_base;
    size_t vram_size;
    struct ttm_device bdev;
};

static inline struct drm_vram_mm *drm_vram_mm_of_bdev(struct ttm_device *bdev)
{
    return container_of(bdev, struct drm_vram_mm, bdev);
}
static inline struct drm_gem_vram_object *drm_gem_vram_of_bo(struct ttm_buffer_object *bo)
{
    return container_of(bo, struct drm_gem_vram_object, bo);
}
static inline struct drm_gem_vram_object *drm_gem_vram_of_gem(struct drm_gem_object *obj)
{
    return drm_gem_vram_of_bo(drm_gem_ttm_of_gem(obj));
}

struct drm_gem_vram_object *drm_gem_vram_create(struct drm_device *dev, size_t size,
                                                unsigned long pg_align);
void drm_gem_vram_put(struct drm_gem_vram_object *gbo);
s64 drm_gem_vram_offset(struct drm_gem_vram_object *gbo);
int drm_gem_vram_pin(struct drm_gem_vram_object *gbo, unsigned long flags);
int drm_gem_vram_unpin(struct drm_gem_vram_object *gbo);
int drm_gem_vram_vmap(struct drm_gem_vram_object *gbo, struct iosys_map *map);
void drm_gem_vram_vunmap(struct drm_gem_vram_object *gbo, struct iosys_map *map);
int drm_gem_vram_fill_create_dumb(struct drm_file *file, struct drm_device *dev,
                                  unsigned long pg_align, unsigned long pitch_align,
                                  struct drm_mode_create_dumb *args);
int drm_gem_vram_driver_dumb_create(struct drm_file *file, struct drm_device *dev,
                                    struct drm_mode_create_dumb *args);
int drm_gem_vram_plane_helper_prepare_fb(struct drm_plane *plane, struct drm_plane_state *state);
void drm_gem_vram_plane_helper_cleanup_fb(struct drm_plane *plane, struct drm_plane_state *state);
int drm_gem_vram_simple_display_pipe_prepare_fb(struct drm_simple_display_pipe *pipe,
                                                struct drm_plane_state *state);
void drm_gem_vram_simple_display_pipe_cleanup_fb(struct drm_simple_display_pipe *pipe,
                                                 struct drm_plane_state *state);
int drmm_vram_helper_init(struct drm_device *dev, u64 vram_base, size_t vram_size);
enum drm_mode_status drm_vram_helper_mode_valid(struct drm_device *dev,
                                                 const struct drm_display_mode *mode);

#define DRM_GEM_VRAM_PLANE_HELPER_FUNCS \
    .prepare_fb = drm_gem_vram_plane_helper_prepare_fb, \
    .cleanup_fb = drm_gem_vram_plane_helper_cleanup_fb

#define DRM_GEM_VRAM_DRIVER \
    .dumb_create = drm_gem_vram_driver_dumb_create, \
    .dumb_map_offset = drm_gem_ttm_dumb_map_offset
#endif
