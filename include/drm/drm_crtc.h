/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_CRTC_H
#define RELIEFNT_DRM_CRTC_H
#include <drm/drm_plane.h>
#include <drm/drm_modes.h>

struct drm_crtc;
struct drm_pending_vblank_event;
struct drm_crtc_state {
    struct drm_crtc *crtc;
    struct drm_atomic_state *state;
    bool enable, active;
    bool planes_changed, mode_changed, active_changed, connectors_changed;
    uint32_t plane_mask, connector_mask, encoder_mask;
    struct drm_display_mode mode, adjusted_mode;
    struct drm_property_blob *mode_blob;
    struct drm_pending_vblank_event *event;
};

static inline bool drm_atomic_crtc_needs_modeset(const struct drm_crtc_state *state)
{
    return state->mode_changed || state->active_changed || state->connectors_changed;
}
struct drm_modeset_acquire_ctx {
    /* ReliefNT already serializes modesets under graphics execution ownership. */
    struct drm_file *file_priv;
};
struct drm_mode_set {
    struct drm_framebuffer *fb;
    struct drm_crtc *crtc;
    struct drm_display_mode *mode;
    uint32_t x, y;
    struct drm_connector **connectors;
    size_t num_connectors;
};
struct drm_crtc_funcs {
    void (*reset)(struct drm_crtc *crtc);
    void (*destroy)(struct drm_crtc *crtc);
    int (*set_config)(struct drm_mode_set *set, struct drm_modeset_acquire_ctx *ctx);
    int (*page_flip)(struct drm_crtc *crtc, struct drm_framebuffer *fb,
                     struct drm_pending_vblank_event *event, uint32_t flags,
                     struct drm_modeset_acquire_ctx *ctx);
};

struct drm_crtc {
    struct drm_mode_object base;
    char *name;
    const struct drm_crtc_funcs *funcs;
    const struct drm_crtc_helper_funcs *helper_private;
    struct drm_device *dev;
    struct drm_crtc *next;
    struct drm_crtc_state *state;
    unsigned int index;
    struct drm_plane *primary, *cursor;
    bool enabled;
    uint32_t x, y, gamma_size;
    struct drm_display_mode mode;
    struct drm_object_properties properties;
};

static inline unsigned int drm_crtc_index(const struct drm_crtc *crtc) { return crtc->index; }
static inline uint32_t drm_crtc_mask(const struct drm_crtc *crtc) { return 1u << crtc->index; }
#define drm_for_each_crtc(crtc, dev) \
    for ((crtc) = (dev)->mode_config.crtc_list; (crtc); (crtc) = (crtc)->next)
int drm_crtc_init_with_planes(struct drm_device *dev, struct drm_crtc *crtc,
                              struct drm_plane *primary, struct drm_plane *cursor,
                              const struct drm_crtc_funcs *funcs, const char *name, ...);
void drm_crtc_cleanup(struct drm_crtc *crtc);
#endif
