/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MODE_CONFIG_H
#define RELIEFNT_DRM_MODE_CONFIG_H
#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_property.h>

struct drm_atomic_state;
struct drm_mode_config_funcs {
    enum drm_mode_status (*mode_valid)(struct drm_device *dev, const struct drm_display_mode *mode);
    int (*atomic_check)(struct drm_device *dev, struct drm_atomic_state *state);
    int (*atomic_commit)(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock);
    struct drm_atomic_state *(*atomic_state_alloc)(struct drm_device *dev);
    void (*atomic_state_clear)(struct drm_atomic_state *state);
    void (*atomic_state_free)(struct drm_atomic_state *state);
    struct drm_framebuffer *(*fb_create)(struct drm_device *dev, struct drm_file *file,
                                         const struct drm_mode_fb_cmd2 *mode_cmd);
    /* ReliefNT backends serialize pending hardware work before querying
     * legacy state. These hooks never receive userspace pointers. */
    int (*prepare)(struct drm_device *dev, uint32_t command);
    int (*atomic_prepare)(struct drm_device *dev, struct drm_atomic_state *state);
    void (*readout)(struct drm_device *dev);
    int (*remove_fb)(struct drm_framebuffer *fb);
};

struct drm_mode_config {
    uint32_t min_width, min_height, max_width, max_height;
    bool fb_modifiers_not_supported;
    const struct drm_mode_config_funcs *funcs;
    unsigned int num_crtc, num_encoder, num_connector, num_total_plane, num_fb;
    struct drm_crtc *crtc_list;
    struct drm_encoder *encoder_list;
    struct drm_connector *connector_list;
    struct drm_plane *plane_list;
    struct list_head property_list;
    struct drm_property *plane_type_property;
    struct drm_property *prop_active, *prop_mode_id, *prop_crtc_id, *prop_fb_id;
    struct drm_property *prop_src_x, *prop_src_y, *prop_src_w, *prop_src_h;
    struct drm_property *prop_crtc_x, *prop_crtc_y, *prop_crtc_w, *prop_crtc_h;
    struct drm_property *prop_fb_damage_clips;
    /* Older SVGA clients received different CRTC_IDs on connectors and planes. */
    struct drm_property *prop_connector_crtc_id;
    struct drm_mode_object *objects[64];
    uint32_t next_id;
    unsigned int num_blob;
    struct drm_kms_output *outputs;
    struct drm_atomic_state *pending;
};

int drm_mode_config_init(struct drm_device *dev);
int drmm_mode_config_init(struct drm_device *dev);
void drm_mode_config_reset(struct drm_device *dev);
void drm_mode_config_cleanup(struct drm_device *dev);
#endif
