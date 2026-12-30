/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_ATOMIC_HELPER_H
#define RELIEFNT_DRM_ATOMIC_HELPER_H
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_state_helper.h>

#define DRM_PLANE_NO_SCALING (1 << 16)
int drm_atomic_helper_check_crtc_primary_plane(struct drm_crtc_state *crtc_state);
int drm_atomic_helper_check_plane_state(struct drm_plane_state *plane_state,
                                        const struct drm_crtc_state *crtc_state,
                                        int min_scale, int max_scale,
                                        bool can_position, bool can_update_disabled);
int drm_atomic_helper_check_modeset(struct drm_device *dev, struct drm_atomic_state *state);
int drm_atomic_helper_check_planes(struct drm_device *dev, struct drm_atomic_state *state);
int drm_atomic_helper_check(struct drm_device *dev, struct drm_atomic_state *state);
int drm_atomic_helper_commit(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock);
int __drm_atomic_helper_set_config(struct drm_mode_set *set, struct drm_atomic_state *state);
int drm_atomic_helper_set_config(struct drm_mode_set *set, struct drm_modeset_acquire_ctx *ctx);
int drm_atomic_helper_disable_all(struct drm_device *dev, struct drm_modeset_acquire_ctx *ctx);
void drm_atomic_helper_shutdown(struct drm_device *dev);
int drm_atomic_helper_swap_state(struct drm_atomic_state *state, bool stall);
void drm_atomic_helper_update_legacy_modeset_state(struct drm_device *dev,
                                                    struct drm_atomic_state *old_state);
int drm_atomic_helper_setup_commit(struct drm_atomic_state *state, bool nonblock);
void drm_atomic_helper_wait_for_dependencies(struct drm_atomic_state *state);
void drm_atomic_helper_wait_for_flip_done(struct drm_device *dev, struct drm_atomic_state *state);
void drm_atomic_helper_commit_hw_done(struct drm_atomic_state *state);
void drm_atomic_helper_commit_cleanup_done(struct drm_atomic_state *state);
void drm_atomic_helper_commit_tail(struct drm_atomic_state *state);
void drm_atomic_helper_commit_tail_rpm(struct drm_atomic_state *state);
void drm_atomic_helper_fake_vblank(struct drm_atomic_state *state);
int drm_atomic_helper_page_flip(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                                struct drm_pending_vblank_event *event, u32 flags,
                                struct drm_modeset_acquire_ctx *ctx);
int drm_atomic_helper_wait_for_fences(struct drm_device *dev, struct drm_atomic_state *state,
                                      bool pre_swap);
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
