/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_ATOMIC_HELPER_H
#define RELIEFNT_DRM_ATOMIC_HELPER_H
#include <drm/drm_atomic.h>

#define DRM_PLANE_NO_SCALING (1 << 16)
int drm_atomic_helper_check_plane_state(struct drm_plane_state *plane_state,
                                        const struct drm_crtc_state *crtc_state,
                                        int min_scale, int max_scale,
                                        bool can_position, bool can_update_disabled);
int drm_atomic_helper_check_modeset(struct drm_device *dev, struct drm_atomic_state *state);
int drm_atomic_helper_check_planes(struct drm_device *dev, struct drm_atomic_state *state);
int drm_atomic_helper_check(struct drm_device *dev, struct drm_atomic_state *state);
int drm_atomic_helper_prepare_planes(struct drm_device *dev, struct drm_atomic_state *state);
void drm_atomic_helper_unprepare_planes(struct drm_device *dev, struct drm_atomic_state *state);
#define DRM_PLANE_COMMIT_ACTIVE_ONLY (1u << 0)
#define DRM_PLANE_COMMIT_NO_DISABLE_AFTER_MODESET (1u << 1)
void drm_atomic_helper_commit_planes(struct drm_device *dev, struct drm_atomic_state *state, uint32_t flags);
void drm_atomic_helper_commit_modeset_disables(struct drm_device *dev, struct drm_atomic_state *state);
void drm_atomic_helper_commit_modeset_enables(struct drm_device *dev, struct drm_atomic_state *state);
void drm_atomic_helper_cleanup_planes(struct drm_device *dev, struct drm_atomic_state *state);

int drm_atomic_helper_update_plane(struct drm_plane *plane, struct drm_crtc *crtc,
                                   struct drm_framebuffer *fb, int crtc_x, int crtc_y,
                                   unsigned int crtc_w, unsigned int crtc_h,
                                   uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
                                   struct drm_modeset_acquire_ctx *ctx);
int drm_atomic_helper_disable_plane(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx);
#endif
