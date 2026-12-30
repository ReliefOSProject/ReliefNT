/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/slab.h>
#include <linux/export.h>
#include <drm/drm_managed.h>

int drm_mode_config_init(struct drm_device *dev)
{
    if (!dev || dev->mode_config.property_list.next)
        return -EINVAL;
    dev->mode_config = (struct drm_mode_config){
        .min_width = 1, .min_height = 1,
        .fb_modifiers_not_supported = true,
    };
    mutex_init(&dev->mode_config.mutex);
    drm_modeset_lock_init(&dev->mode_config.connection_mutex);
    mutex_init(&dev->mode_config.idr_mutex);
    idr_init(&dev->mode_config.object_idr);
    mutex_init(&dev->mode_config.blob_lock);
    INIT_LIST_HEAD(&dev->mode_config.property_blob_list);
    spin_lock_init(&dev->mode_config.connector_list_lock);
    INIT_LIST_HEAD(&dev->mode_config.privobj_list);
    INIT_LIST_HEAD(&dev->mode_config.crtc_list);
    INIT_LIST_HEAD(&dev->mode_config.encoder_list);
    INIT_LIST_HEAD(&dev->mode_config.connector_list);
    INIT_LIST_HEAD(&dev->mode_config.plane_list);
    mutex_init(&dev->mode_config.fb_lock);
    INIT_LIST_HEAD(&dev->mode_config.fb_list);
    INIT_LIST_HEAD(&dev->mode_config.property_list);
    int ret = drm_mode_create_standard_properties(dev);
    if (ret) drm_mode_config_cleanup(dev);
    return ret;
}

static void drm_modeset_release(struct drm_device *dev, void *unused)
{
    (void)unused;
    if (dev->mode_config.property_list.next) drm_mode_config_cleanup(dev);
}

/** @brief Initialize KMS and schedule cleanup at the last DRM reference.
 * @param dev Unpublished DRM device retained by the probing driver.
 * @return Zero or negative errno. Failure leaves no initialized mode objects.
 */
int drmm_mode_config_init(struct drm_device *dev)
{
    int ret = drm_mode_config_init(dev);
    if (ret) return ret;
    return drmm_add_action_or_reset(dev, drm_modeset_release, NULL);
}
EXPORT_SYMBOL(drmm_mode_config_init);

void drm_mode_config_reset(struct drm_device *dev)
{
    struct drm_plane *plane;
    struct drm_crtc *crtc;
    struct drm_encoder *encoder;
    drm_for_each_plane(plane, dev)
        if (plane->funcs->reset) plane->funcs->reset(plane);
    drm_for_each_crtc(crtc, dev)
        if (crtc->funcs->reset) crtc->funcs->reset(crtc);
    drm_for_each_encoder(encoder, dev)
        if (encoder->funcs->reset) encoder->funcs->reset(encoder);
    struct drm_connector *c;
    list_for_each_entry(c, &dev->mode_config.connector_list, head)
        if (c->funcs->reset) c->funcs->reset(c);
}
EXPORT_SYMBOL(drm_mode_config_reset);

/* A driver's destroy callback performs the matching cleanup and may free
 * the enclosing object. Never follow a link through that object afterwards. */
void drm_mode_config_cleanup(struct drm_device *dev)
{
    struct drm_mode_config *config = &dev->mode_config;
    while (!list_empty(&config->encoder_list)) {
        struct drm_encoder *encoder = list_first_entry(&config->encoder_list, struct drm_encoder, head);
        if (encoder->funcs->destroy) encoder->funcs->destroy(encoder);
        else drm_encoder_cleanup(encoder);
    }
    while (!list_empty(&config->connector_list)) {
        struct drm_connector *conn = list_first_entry(&config->connector_list, struct drm_connector, head);
        if (conn->funcs->destroy) conn->funcs->destroy(conn);
        else drm_connector_cleanup(conn);
    }
    while (!list_empty(&config->plane_list)) {
        struct drm_plane *plane = list_first_entry(&config->plane_list, struct drm_plane, head);
        if (plane->funcs->destroy) plane->funcs->destroy(plane);
        else drm_plane_cleanup(plane);
    }
    while (!list_empty(&config->crtc_list)) {
        struct drm_crtc *crtc = list_first_entry(&config->crtc_list, struct drm_crtc, head);
        if (crtc->funcs->destroy) crtc->funcs->destroy(crtc);
        else drm_crtc_cleanup(crtc);
    }
    while (config->property_list.next && !list_empty(&config->property_list))
        drm_property_destroy(dev, list_first_entry(&config->property_list, struct drm_property, head));
    drm_modeset_lock_fini(&config->connection_mutex);
    idr_destroy(&config->object_idr);
    *config = (struct drm_mode_config){0};
}
EXPORT_SYMBOL(drm_mode_config_cleanup);

int drm_connector_attach_encoder(struct drm_connector *connector, struct drm_encoder *encoder)
{
    if (!connector || connector->encoder || !encoder || !encoder->dev || connector->dev != encoder->dev ||
        encoder->index >= 32)
        return -EINVAL;
    connector->possible_encoders |= drm_encoder_mask(encoder);
    return 0;
}
EXPORT_SYMBOL(drm_connector_attach_encoder);

/** @brief Create the property objects shared by every pipeline on this device. */
int drm_mode_create_standard_properties(struct drm_device *dev)
{
    struct drm_mode_config *cfg = &dev->mode_config;
    static const struct drm_prop_enum_list plane_types[] = {
        { DRM_PLANE_TYPE_OVERLAY, "Overlay" }, { DRM_PLANE_TYPE_PRIMARY, "Primary" },
        { DRM_PLANE_TYPE_CURSOR, "Cursor" },
    };
    static const struct drm_prop_enum_list power[] = {
        { DRM_MODE_DPMS_ON, "On" }, { DRM_MODE_DPMS_STANDBY, "Standby" },
        { DRM_MODE_DPMS_SUSPEND, "Suspend" }, { DRM_MODE_DPMS_OFF, "Off" },
    };
    static const struct drm_prop_enum_list link[] = {
        { DRM_MODE_LINK_STATUS_GOOD, "Good" }, { DRM_MODE_LINK_STATUS_BAD, "Bad" },
    };
    const u32 immutable = DRM_MODE_PROP_IMMUTABLE;
    const u32 atomic = DRM_MODE_PROP_ATOMIC;
    cfg->edid_property = drm_property_create(dev, immutable | DRM_MODE_PROP_BLOB, "EDID", 0);
    cfg->dpms_property = drm_property_create_enum(dev, 0, "DPMS", power, 4);
    cfg->path_property = drm_property_create(dev, immutable | DRM_MODE_PROP_BLOB, "PATH", 0);
    cfg->tile_property = drm_property_create(dev, immutable | DRM_MODE_PROP_BLOB, "TILE", 0);
    cfg->link_status_property = drm_property_create_enum(dev, 0, "link-status", link, 2);
    cfg->non_desktop_property = drm_property_create_bool(dev, immutable, "non-desktop");
    cfg->plane_type_property = drm_property_create_enum(dev, immutable, "type", plane_types, 3);
    if (!cfg->edid_property || !cfg->dpms_property || !cfg->path_property ||
        !cfg->tile_property || !cfg->link_status_property || !cfg->non_desktop_property ||
        !cfg->plane_type_property) return -ENOMEM;
    cfg->prop_src_x = drm_property_create_range(dev, atomic, "SRC_X", 0, UINT32_MAX);
    cfg->prop_src_y = drm_property_create_range(dev, atomic, "SRC_Y", 0, UINT32_MAX);
    cfg->prop_src_w = drm_property_create_range(dev, atomic, "SRC_W", 0, UINT32_MAX);
    cfg->prop_src_h = drm_property_create_range(dev, atomic, "SRC_H", 0, UINT32_MAX);
    cfg->prop_crtc_x = drm_property_create_signed_range(dev, atomic, "CRTC_X", INT32_MIN, INT32_MAX);
    cfg->prop_crtc_y = drm_property_create_signed_range(dev, atomic, "CRTC_Y", INT32_MIN, INT32_MAX);
    cfg->prop_crtc_w = drm_property_create_range(dev, atomic, "CRTC_W", 0, INT32_MAX);
    cfg->prop_crtc_h = drm_property_create_range(dev, atomic, "CRTC_H", 0, INT32_MAX);
    if (!cfg->prop_src_x || !cfg->prop_src_y || !cfg->prop_src_w || !cfg->prop_src_h ||
        !cfg->prop_crtc_x || !cfg->prop_crtc_y || !cfg->prop_crtc_w || !cfg->prop_crtc_h)
        return -ENOMEM;
    cfg->prop_fb_id = drm_property_create_object(dev, atomic, "FB_ID", DRM_MODE_OBJECT_FB);
    cfg->prop_crtc_id = drm_property_create_object(dev, atomic, "CRTC_ID", DRM_MODE_OBJECT_CRTC);
    cfg->prop_fb_damage_clips = drm_property_create(dev, atomic | DRM_MODE_PROP_BLOB,
                                                   "FB_DAMAGE_CLIPS", 0);
    cfg->degamma_lut_property = drm_property_create(dev, DRM_MODE_PROP_BLOB, "DEGAMMA_LUT", 0);
    cfg->degamma_lut_size_property = drm_property_create_range(dev, immutable, "DEGAMMA_LUT_SIZE",
                                                               0, UINT32_MAX);
    cfg->ctm_property = drm_property_create(dev, DRM_MODE_PROP_BLOB, "CTM", 0);
    cfg->gamma_lut_property = drm_property_create(dev, DRM_MODE_PROP_BLOB, "GAMMA_LUT", 0);
    cfg->gamma_lut_size_property = drm_property_create_range(dev, immutable, "GAMMA_LUT_SIZE",
                                                             0, UINT32_MAX);
    if (!cfg->degamma_lut_property || !cfg->degamma_lut_size_property || !cfg->ctm_property ||
        !cfg->gamma_lut_property || !cfg->gamma_lut_size_property) return -ENOMEM;
    cfg->prop_active = drm_property_create_bool(dev, atomic, "ACTIVE");
    cfg->prop_mode_id = drm_property_create(dev, atomic | DRM_MODE_PROP_BLOB, "MODE_ID", 0);
    cfg->prop_in_fence_fd = drm_property_create_signed_range(dev, atomic, "IN_FENCE_FD", -1, INT32_MAX);
    cfg->prop_out_fence_ptr = drm_property_create_range(dev, atomic, "OUT_FENCE_PTR", 0, UINT64_MAX);
    if (!cfg->prop_in_fence_fd || !cfg->prop_out_fence_ptr) return -ENOMEM;
    if (!cfg->prop_fb_id || !cfg->prop_crtc_id || !cfg->prop_fb_damage_clips ||
        !cfg->prop_active || !cfg->prop_mode_id) return -ENOMEM;
    return 0;
}

int drm_mode_create_suggested_offset_properties(struct drm_device *dev)
{
    struct drm_mode_config *cfg = &dev->mode_config;
    if (!cfg->suggested_x_property)
        cfg->suggested_x_property = drm_property_create_range(dev, DRM_MODE_PROP_IMMUTABLE,
                                                             "suggested X", 0, UINT32_MAX);
    if (!cfg->suggested_y_property)
        cfg->suggested_y_property = drm_property_create_range(dev, DRM_MODE_PROP_IMMUTABLE,
                                                             "suggested Y", 0, UINT32_MAX);
    return cfg->suggested_x_property && cfg->suggested_y_property ? 0 : -ENOMEM;
}
EXPORT_SYMBOL(drm_mode_create_suggested_offset_properties);

void drm_connector_attach_edid_property(struct drm_connector *connector)
{
    drm_object_attach_property(&connector->base, connector->dev->mode_config.edid_property, 0);
}
EXPORT_SYMBOL(drm_connector_attach_edid_property);
