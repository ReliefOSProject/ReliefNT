/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"

int svga_properties_init(struct drm_device *dev)
{
    int ret = drm_mode_create_suggested_offset_properties(dev);
    if (ret) return ret;
    svga.hotplug_mode_update_property = drm_property_create_bool(dev,
        DRM_MODE_PROP_IMMUTABLE, "hotplug_mode_update");
    if (!svga.hotplug_mode_update_property) return -ENOMEM;
    struct drm_connector *connector;
    list_for_each_entry(connector, &dev->mode_config.connector_list, head) {
        drm_object_attach_property(&connector->base, svga.hotplug_mode_update_property, 1);
        drm_object_attach_property(&connector->base, dev->mode_config.suggested_x_property, 0);
        drm_object_attach_property(&connector->base, dev->mode_config.suggested_y_property, 0);
    }
    struct drm_plane *plane;
    drm_for_each_plane(plane, dev) {
        if (plane->type == DRM_PLANE_TYPE_PRIMARY) drm_plane_enable_fb_damage_clips(plane);
    }
    return 0;
}

/** @brief Expose the host's suggested desktop coordinates. */
void svga_properties_readout(struct vmw_display_unit *out)
{
    unsigned int unit = drm_crtc_index(&out->crtc);
    const struct drm_mode_config *cfg = &out->connector.dev->mode_config;
    drm_object_property_set_value(&out->connector.base, cfg->suggested_x_property, svga_layout[unit].x);
    drm_object_property_set_value(&out->connector.base, cfg->suggested_y_property, svga_layout[unit].y);
}
