/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_CONNECTOR_H
#define RELIEFNT_DRM_CONNECTOR_H
#include <drm/drm_encoder.h>
#include <drm/drm_modes.h>

enum drm_connector_status {
    connector_status_connected = 1,
    connector_status_disconnected = 2,
    connector_status_unknown = 3,
};

struct drm_connector;
struct drm_connector_state {
    struct drm_connector *connector;
    struct drm_atomic_state *state;
    struct drm_crtc *crtc;
    struct drm_encoder *best_encoder;
};
struct drm_connector_funcs {
    void (*reset)(struct drm_connector *connector);
    void (*destroy)(struct drm_connector *connector);
    enum drm_connector_status (*detect)(struct drm_connector *connector, bool force);
    int (*fill_modes)(struct drm_connector *connector, uint32_t max_width, uint32_t max_height);
};

struct drm_connector {
    struct drm_mode_object base;
    char *name;
    struct drm_property_blob *edid_blob_ptr;
    struct drm_device *dev;
    struct drm_connector *next;
    struct drm_connector_state *state;
    unsigned int index;
    int connector_type, connector_type_id;
    enum drm_connector_status status;
    struct {
        uint32_t width_mm, height_mm, subpixel_order;
    } display_info;
    uint32_t possible_encoders;
    struct drm_encoder *encoder;
    const struct drm_connector_funcs *funcs;
    const struct drm_connector_helper_funcs *helper_private;
    struct list_head modes, probed_modes;
    struct drm_object_properties properties;
};

int drm_connector_attach_encoder(struct drm_connector *connector, struct drm_encoder *encoder);
static inline unsigned int drm_connector_index(const struct drm_connector *connector)
{
    return connector->index;
}
static inline uint32_t drm_connector_mask(const struct drm_connector *connector)
{
    return 1u << drm_connector_index(connector);
}
int drm_connector_init(struct drm_device *dev, struct drm_connector *connector,
                       const struct drm_connector_funcs *funcs, int connector_type);
void drm_connector_cleanup(struct drm_connector *connector);
#endif
