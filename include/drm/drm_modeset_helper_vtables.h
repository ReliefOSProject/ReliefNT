/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MODESET_HELPER_VTABLES_H
#define RELIEFNT_DRM_MODESET_HELPER_VTABLES_H
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>

struct drm_atomic_state;
struct drm_scanout_buffer;
struct drm_mode_config_helper_funcs {
    void (*atomic_commit_tail)(struct drm_atomic_state *state);
    int (*atomic_commit_setup)(struct drm_atomic_state *state);
};
struct drm_plane_helper_funcs {
    int (*get_scanout_buffer)(struct drm_plane *plane, struct drm_scanout_buffer *sb);
    void (*panic_flush)(struct drm_plane *plane);
    int (*prepare_fb)(struct drm_plane *plane, struct drm_plane_state *new_state);
    void (*cleanup_fb)(struct drm_plane *plane, struct drm_plane_state *old_state);
    int (*begin_fb_access)(struct drm_plane *plane, struct drm_plane_state *new_state);
    void (*end_fb_access)(struct drm_plane *plane, struct drm_plane_state *old_state);
    int (*atomic_check)(struct drm_plane *plane, struct drm_atomic_state *state);
    void (*atomic_update)(struct drm_plane *plane, struct drm_atomic_state *state);
    void (*atomic_disable)(struct drm_plane *plane, struct drm_atomic_state *state);
};
static inline void drm_plane_helper_add(struct drm_plane *plane, const struct drm_plane_helper_funcs *funcs)
{
    plane->helper_private = funcs;
}
struct drm_crtc_helper_funcs {
    enum drm_mode_status (*mode_valid)(struct drm_crtc *crtc, const struct drm_display_mode *mode);
    int (*atomic_check)(struct drm_crtc *crtc, struct drm_atomic_state *state);
    void (*atomic_begin)(struct drm_crtc *crtc, struct drm_atomic_state *state);
    void (*atomic_flush)(struct drm_crtc *crtc, struct drm_atomic_state *state);
    void (*atomic_enable)(struct drm_crtc *crtc, struct drm_atomic_state *state);
    void (*atomic_disable)(struct drm_crtc *crtc, struct drm_atomic_state *state);
};
static inline void drm_crtc_helper_add(struct drm_crtc *crtc, const struct drm_crtc_helper_funcs *funcs)
{
    crtc->helper_private = funcs;
}

struct drm_connector_helper_funcs {
    int (*atomic_check)(struct drm_connector *connector, struct drm_atomic_state *state);
    struct drm_encoder *(*atomic_best_encoder)(struct drm_connector *connector,
                                               struct drm_atomic_state *state);
    int (*get_modes)(struct drm_connector *connector);
    enum drm_mode_status (*mode_valid)(struct drm_connector *connector,
                                      struct drm_display_mode *mode);
};
static inline void drm_connector_helper_add(struct drm_connector *connector,
                                           const struct drm_connector_helper_funcs *funcs)
{
    connector->helper_private = funcs;
}
#endif
