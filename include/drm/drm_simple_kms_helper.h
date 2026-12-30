/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_DRM_SIMPLE_KMS_HELPER_H
#define __LINUX_DRM_SIMPLE_KMS_HELPER_H
#include <drm/drm_crtc.h>
#include <drm/drm_encoder.h>
#include <drm/drm_plane.h>

struct drm_simple_display_pipe;
struct drm_connector;
struct drm_bridge;
struct drm_simple_display_pipe_funcs {
    enum drm_mode_status (*mode_valid)(struct drm_simple_display_pipe *,
                                        const struct drm_display_mode *);
    void (*enable)(struct drm_simple_display_pipe *, struct drm_crtc_state *,
                   struct drm_plane_state *);
    void (*disable)(struct drm_simple_display_pipe *);
    int (*check)(struct drm_simple_display_pipe *, struct drm_plane_state *,
                 struct drm_crtc_state *);
    void (*update)(struct drm_simple_display_pipe *, struct drm_plane_state *);
    int (*prepare_fb)(struct drm_simple_display_pipe *, struct drm_plane_state *);
    void (*cleanup_fb)(struct drm_simple_display_pipe *, struct drm_plane_state *);
    int (*begin_fb_access)(struct drm_simple_display_pipe *, struct drm_plane_state *);
    void (*end_fb_access)(struct drm_simple_display_pipe *, struct drm_plane_state *);
    int (*enable_vblank)(struct drm_simple_display_pipe *);
    void (*disable_vblank)(struct drm_simple_display_pipe *);
    void (*reset_crtc)(struct drm_simple_display_pipe *);
    struct drm_crtc_state *(*duplicate_crtc_state)(struct drm_simple_display_pipe *);
    void (*destroy_crtc_state)(struct drm_simple_display_pipe *, struct drm_crtc_state *);
    void (*reset_plane)(struct drm_simple_display_pipe *);
    struct drm_plane_state *(*duplicate_plane_state)(struct drm_simple_display_pipe *);
    void (*destroy_plane_state)(struct drm_simple_display_pipe *, struct drm_plane_state *);
};

/** @brief One primary plane, one CRTC and the encoder driving an optional connector. */
struct drm_simple_display_pipe {
    struct drm_crtc crtc;
    struct drm_plane plane;
    struct drm_encoder encoder;
    struct drm_connector *connector;
    const struct drm_simple_display_pipe_funcs *funcs;
};
int drm_simple_display_pipe_init(struct drm_device *dev, struct drm_simple_display_pipe *pipe,
                                 const struct drm_simple_display_pipe_funcs *funcs,
                                 const u32 *formats, unsigned int format_count,
                                 const u64 *format_modifiers, struct drm_connector *connector);
int drm_simple_encoder_init(struct drm_device *dev, struct drm_encoder *encoder, int encoder_type);
void *__drmm_simple_encoder_alloc(struct drm_device *dev, size_t size, size_t offset, int encoder_type);
#define drmm_simple_encoder_alloc(dev, type, member, encoder_type) \
    ((type *)__drmm_simple_encoder_alloc(dev, sizeof(type), offsetof(type, member), encoder_type))
#endif
