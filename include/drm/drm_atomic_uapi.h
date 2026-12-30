/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_ATOMIC_UAPI_H
#define RELIEFNT_DRM_ATOMIC_UAPI_H
#include <drm/drm_atomic.h>
int drm_atomic_set_mode_for_crtc(struct drm_crtc_state *state, const struct drm_display_mode *mode);
int drm_atomic_set_mode_prop_for_crtc(struct drm_crtc_state *state, struct drm_property_blob *blob);
int drm_atomic_set_crtc_for_plane(struct drm_plane_state *plane_state, struct drm_crtc *crtc);
void drm_atomic_set_fb_for_plane(struct drm_plane_state *plane_state, struct drm_framebuffer *fb);
int drm_atomic_set_crtc_for_connector(struct drm_connector_state *conn_state, struct drm_crtc *crtc);
#endif
