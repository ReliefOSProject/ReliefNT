/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_GEM_ATOMIC_HELPER_H
#define DRM_GEM_ATOMIC_HELPER_H
#include <drm/drm_plane.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_format_helper.h>
#include <linux/iosys-map.h>

struct drm_shadow_plane_state {
    struct drm_plane_state base;
    struct iosys_map map[DRM_FORMAT_MAX_PLANES], data[DRM_FORMAT_MAX_PLANES];
    struct drm_format_conv_state fmtcnv_state;
};

static inline struct drm_shadow_plane_state *to_drm_shadow_plane_state(struct drm_plane_state *ps)
{
    return container_of(ps, struct drm_shadow_plane_state, base);
}

void drm_gem_reset_shadow_plane(struct drm_plane *plane);
struct drm_plane_state *drm_gem_duplicate_shadow_plane_state(struct drm_plane *plane);
void drm_gem_destroy_shadow_plane_state(struct drm_plane *plane, struct drm_plane_state *ps);
int drm_gem_begin_shadow_fb_access(struct drm_plane *plane, struct drm_plane_state *ps);
void drm_gem_end_shadow_fb_access(struct drm_plane *plane, struct drm_plane_state *ps);

#define DRM_GEM_SHADOW_PLANE_FUNCS \
    .reset = drm_gem_reset_shadow_plane, \
    .atomic_duplicate_state = drm_gem_duplicate_shadow_plane_state, \
    .atomic_destroy_state = drm_gem_destroy_shadow_plane_state
#define DRM_GEM_SHADOW_PLANE_HELPER_FUNCS \
    .begin_fb_access = drm_gem_begin_shadow_fb_access, \
    .end_fb_access = drm_gem_end_shadow_fb_access

int drm_gem_plane_helper_prepare_fb(struct drm_plane *plane, struct drm_plane_state *state);
#endif
