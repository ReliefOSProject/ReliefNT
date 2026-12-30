/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_ATOMIC_STATE_HELPER_H
#define DRM_ATOMIC_STATE_HELPER_H
#include <drm/drm_atomic.h>

void __drm_atomic_helper_private_obj_duplicate_state(struct drm_private_obj *obj,
                                                      struct drm_private_state *state);

void __drm_atomic_helper_crtc_state_reset(struct drm_crtc_state *state, struct drm_crtc *crtc);
void __drm_atomic_helper_crtc_reset(struct drm_crtc *crtc, struct drm_crtc_state *state);
void drm_atomic_helper_crtc_reset(struct drm_crtc *crtc);
void __drm_atomic_helper_crtc_duplicate_state(struct drm_crtc *crtc, struct drm_crtc_state *state);
struct drm_crtc_state *drm_atomic_helper_crtc_duplicate_state(struct drm_crtc *crtc);
void __drm_atomic_helper_crtc_destroy_state(struct drm_crtc_state *state);
void drm_atomic_helper_crtc_destroy_state(struct drm_crtc *crtc, struct drm_crtc_state *state);

void __drm_atomic_helper_plane_state_reset(struct drm_plane_state *state, struct drm_plane *plane);
void __drm_atomic_helper_plane_reset(struct drm_plane *plane, struct drm_plane_state *state);
void drm_atomic_helper_plane_reset(struct drm_plane *plane);
void __drm_atomic_helper_plane_duplicate_state(struct drm_plane *plane, struct drm_plane_state *state);
struct drm_plane_state *drm_atomic_helper_plane_duplicate_state(struct drm_plane *plane);
void __drm_atomic_helper_plane_destroy_state(struct drm_plane_state *state);
void drm_atomic_helper_plane_destroy_state(struct drm_plane *plane, struct drm_plane_state *state);

void __drm_atomic_helper_connector_state_reset(struct drm_connector_state *state, struct drm_connector *connector);
void __drm_atomic_helper_connector_reset(struct drm_connector *connector, struct drm_connector_state *state);
void drm_atomic_helper_connector_reset(struct drm_connector *connector);
void __drm_atomic_helper_connector_duplicate_state(struct drm_connector *connector, struct drm_connector_state *state);
struct drm_connector_state *drm_atomic_helper_connector_duplicate_state(struct drm_connector *connector);
void __drm_atomic_helper_connector_destroy_state(struct drm_connector_state *state);
void drm_atomic_helper_connector_destroy_state(struct drm_connector *connector, struct drm_connector_state *state);

#endif
