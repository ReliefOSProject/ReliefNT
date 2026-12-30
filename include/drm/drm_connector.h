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
struct edid;
int drm_connector_update_edid_property(struct drm_connector *connector, const struct edid *edid);
struct drm_connector_state {
    struct drm_connector *connector;
    struct drm_atomic_state *state;
    struct drm_crtc_commit *commit;
    struct drm_crtc *crtc;
    struct drm_encoder *best_encoder;
    u32 link_status;
};
struct drm_connector_funcs {
    int (*atomic_set_property)(struct drm_connector *connector, struct drm_connector_state *state,
                               struct drm_property *property, u64 value);
    int (*atomic_get_property)(struct drm_connector *connector, const struct drm_connector_state *state,
                               struct drm_property *property, u64 *value);
    void (*reset)(struct drm_connector *connector);
    struct drm_connector_state *(*atomic_duplicate_state)(struct drm_connector *connector);
    void (*atomic_destroy_state)(struct drm_connector *connector, struct drm_connector_state *state);
    void (*destroy)(struct drm_connector *connector);
    enum drm_connector_status (*detect)(struct drm_connector *connector, bool force);
    int (*fill_modes)(struct drm_connector *connector, uint32_t max_width, uint32_t max_height);
};

struct drm_connector {
    struct drm_mode_object base;
    char *name;
    struct device *kdev;
    int dpms;
    struct drm_property_blob *edid_blob_ptr;
    struct drm_device *dev;
    struct list_head head;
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

void drm_connector_attach_edid_property(struct drm_connector *connector);
int drm_mode_create_suggested_offset_properties(struct drm_device *dev);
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
int drm_connector_register(struct drm_connector *connector);
void drm_connector_unregister(struct drm_connector *connector);
void drm_connector_cleanup(struct drm_connector *connector);
#define obj_to_connector(obj) container_of(obj, struct drm_connector, base)
static inline struct drm_connector *drm_connector_lookup(struct drm_device *dev,
                                            struct drm_file *file, u32 id)
{
    struct drm_mode_object *obj = drm_mode_object_find(dev, file, id, DRM_MODE_OBJECT_CONNECTOR);
    return obj ? obj_to_connector(obj) : NULL;
}
#endif
