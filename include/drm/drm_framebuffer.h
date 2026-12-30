/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_FRAMEBUFFER_H
#define RELIEFNT_DRM_FRAMEBUFFER_H
#include <drm/drm_mode_object.h>
#include <drm/drm_fourcc.h>

struct drm_gem_object;
struct drm_file;

struct drm_framebuffer;
struct drm_clip_rect;
struct drm_framebuffer_funcs {
    int (*dirty)(struct drm_framebuffer *fb, struct drm_file *file, unsigned int flags,
                 unsigned int color, struct drm_clip_rect *clips, unsigned int num_clips);
    void (*destroy)(struct drm_framebuffer *fb);
    int (*create_handle)(struct drm_framebuffer *fb, struct drm_file *file, uint32_t *handle);
};

#define DRM_FORMAT_MAX_PLANES 4
struct drm_format_info {
    uint32_t format;
    uint8_t depth, num_planes, cpp[4];
};

struct drm_framebuffer {
    struct drm_device *dev;
    struct list_head head;
    struct drm_mode_object base;
    const struct drm_framebuffer_funcs *funcs;
    const struct drm_format_info *format;
    unsigned int width, height, pitches[4], offsets[4];
    uint64_t modifier;
    uint32_t flags;
    struct drm_gem_object *obj[4];
    struct list_head filp_head;
};

const struct drm_format_info *drm_format_info(uint32_t format);
int drm_framebuffer_check_src_coords(uint32_t src_x, uint32_t src_y,
                                     uint32_t src_w, uint32_t src_h,
                                     const struct drm_framebuffer *fb);
int drm_framebuffer_init(struct drm_device *dev, struct drm_framebuffer *fb,
                         const struct drm_framebuffer_funcs *funcs);
struct drm_framebuffer *drm_framebuffer_lookup(struct drm_device *dev, struct drm_file *file,
                                              uint32_t id);
void drm_framebuffer_cleanup(struct drm_framebuffer *fb);
void drm_framebuffer_unregister_private(struct drm_framebuffer *fb);
void drm_framebuffer_remove(struct drm_framebuffer *fb);
static inline uint32_t drm_framebuffer_read_refcount(const struct drm_framebuffer *fb)
{
    return kref_read(&fb->base.refcount);
}
static inline void drm_framebuffer_get(struct drm_framebuffer *fb)
{
    drm_mode_object_get(&fb->base);
}
static inline void drm_framebuffer_put(struct drm_framebuffer *fb)
{
    drm_mode_object_put(&fb->base);
}
#define obj_to_fb(obj) container_of(obj, struct drm_framebuffer, base)
#endif
