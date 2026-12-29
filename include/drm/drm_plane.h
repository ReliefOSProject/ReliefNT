/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_PLANE_H
#define RELIEFNT_DRM_PLANE_H
#include <drm/drm_mode_object.h>
#include <drm/drm_rect.h>

enum drm_plane_type {
    DRM_PLANE_TYPE_OVERLAY,
    DRM_PLANE_TYPE_PRIMARY,
    DRM_PLANE_TYPE_CURSOR,
};

struct drm_plane;
struct drm_crtc;
struct drm_framebuffer;
struct drm_modeset_acquire_ctx;
struct drm_plane_state {
    struct drm_plane *plane;
    struct drm_atomic_state *state;
    struct drm_crtc *crtc;
    struct drm_framebuffer *fb;
    int32_t crtc_x, crtc_y;
    uint32_t crtc_w, crtc_h;
    uint32_t src_x, src_y, src_w, src_h;
    uint32_t rotation;
    struct drm_rect src, dst;
    bool visible;
    int32_t hotspot_x, hotspot_y;
    struct drm_property_blob *fb_damage_clips;
    bool fb_changed;
};
static inline struct drm_rect drm_plane_state_src(const struct drm_plane_state *s)
{
    return DRM_RECT_INIT(s->src_x, s->src_y, s->src_w, s->src_h);
}
static inline struct drm_rect drm_plane_state_dest(const struct drm_plane_state *s)
{
    return DRM_RECT_INIT(s->crtc_x, s->crtc_y, s->crtc_w, s->crtc_h);
}
struct drm_plane_funcs {
    int (*update_plane)(struct drm_plane *plane, struct drm_crtc *crtc,
                        struct drm_framebuffer *fb, int crtc_x, int crtc_y,
                        unsigned int crtc_w, unsigned int crtc_h,
                        uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
                        struct drm_modeset_acquire_ctx *ctx);
    int (*disable_plane)(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx);
    void (*reset)(struct drm_plane *plane);
    void (*destroy)(struct drm_plane *plane);
    bool (*format_mod_supported)(struct drm_plane *plane, uint32_t format, uint64_t modifier);
};

struct drm_plane {
    struct drm_mode_object base;
    char *name;
    const struct drm_plane_funcs *funcs;
    const struct drm_plane_helper_funcs *helper_private;
    struct drm_device *dev;
    struct drm_plane *next;
    struct drm_plane_state *state;
    struct drm_property *hotspot_x_property, *hotspot_y_property;
    unsigned int index;
    enum drm_plane_type type;
    uint32_t possible_crtcs;
    uint32_t *format_types;
    uint64_t *modifiers;
    unsigned int modifier_count;
    unsigned int format_count;
    struct drm_crtc *crtc;
    struct drm_framebuffer *fb;
    bool owns_fb;
    struct drm_object_properties properties;
};

static inline unsigned int drm_plane_index(const struct drm_plane *plane) { return plane->index; }
static inline uint32_t drm_plane_mask(const struct drm_plane *plane) { return 1u << plane->index; }
#define drm_for_each_plane(plane, dev) \
    for ((plane) = (dev)->mode_config.plane_list; (plane); (plane) = (plane)->next)
int drm_universal_plane_init(struct drm_device *dev, struct drm_plane *plane,
                             uint32_t possible_crtcs, const struct drm_plane_funcs *funcs,
                             const uint32_t *formats, unsigned int format_count,
                             const uint64_t *format_modifiers, enum drm_plane_type type,
                             const char *name, ...);
bool drm_plane_has_format(struct drm_plane *plane, uint32_t format, uint64_t modifier);
bool drm_any_plane_has_format(struct drm_device *dev, uint32_t format, uint64_t modifier);
void drm_plane_cleanup(struct drm_plane *plane);
#endif
