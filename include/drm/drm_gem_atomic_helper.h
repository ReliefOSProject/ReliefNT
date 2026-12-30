/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_GEM_ATOMIC_HELPER_H
#define DRM_GEM_ATOMIC_HELPER_H
struct drm_plane;
struct drm_plane_state;
int drm_gem_plane_helper_prepare_fb(struct drm_plane *plane, struct drm_plane_state *state);
#endif
