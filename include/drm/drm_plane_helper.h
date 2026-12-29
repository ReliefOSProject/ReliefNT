/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_PLANE_HELPER_H
#define RELIEFNT_DRM_PLANE_HELPER_H
#include <drm/drm_plane.h>

int drm_plane_helper_update_primary(struct drm_plane *plane, struct drm_crtc *crtc,
                                    struct drm_framebuffer *fb, int crtc_x, int crtc_y,
                                    unsigned int crtc_w, unsigned int crtc_h,
                                    uint32_t src_x, uint32_t src_y, uint32_t src_w, uint32_t src_h,
                                    struct drm_modeset_acquire_ctx *ctx);
int drm_plane_helper_disable_primary(struct drm_plane *plane, struct drm_modeset_acquire_ctx *ctx);
#endif
