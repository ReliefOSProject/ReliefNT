/* SPDX-License-Identifier: Apache-2.0 */
#include "kms.h"

static const struct drm_kms_property properties[] = {
    {.id = SVGA_SUGGESTED_X_ID, .name = "suggested X", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_IMMUTABLE,
     .count = 2, .values = {0, INT32_MAX}},
    {.id = SVGA_SUGGESTED_Y_ID, .name = "suggested Y", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_IMMUTABLE,
     .count = 2, .values = {0, INT32_MAX}},
    {.id = SVGA_HOTPLUG_MODE_ID, .name = "hotplug_mode_update", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_IMMUTABLE,
     .count = 2, .values = {0, 1}},
};

int svga_properties_init(struct drm_device *dev)
{
    for (unsigned int i = 0; i < sizeof(properties) / sizeof(properties[0]); ++i) {
        int ret = drm_kms_property_add(dev, &properties[i]);
        if (ret)
            return ret;
    }
    for (unsigned int i = 0; i < dev->mode_config.num_crtc; ++i) {
        struct drm_kms_output *out = &dev->mode_config.outputs[i];
        int ret = drm_kms_attach(&out->connector.base, SVGA_SUGGESTED_X_ID, 0);
        if (!ret)
            ret = drm_kms_attach(&out->connector.base, SVGA_SUGGESTED_Y_ID, 0);
        if (!ret)
            ret = drm_kms_attach(&out->connector.base, SVGA_HOTPLUG_MODE_ID, 1);
        if (ret)
            return ret;
    }
    return drm_kms_atomic_properties_init(dev, 0x10);
}

/* Hardware owns these references until the next commit. Atomic getters
 * duplicate and pin them before passing the proposed state to the driver. */
void svga_properties_readout(struct drm_kms_output *out)
{
    unsigned int unit = out->crtc.index;
    const struct svga_scanout *s = &svga_scanouts[unit];
    drm_kms_set(&out->connector.base, SVGA_SUGGESTED_X_ID, svga_layout[unit].x);
    drm_kms_set(&out->connector.base, SVGA_SUGGESTED_Y_ID, svga_layout[unit].y);
    out->crtc_state = (struct drm_crtc_state){
        .crtc = &out->crtc, .active = s->active, .enable = s->mode_blob != NULL,
        .mode_blob = s->mode_blob, .mode = out->crtc.mode, .adjusted_mode = out->crtc.mode,
        .connector_mask = s->connector_routed ? drm_connector_mask(&out->connector) : 0,
        .encoder_mask = s->connector_routed ? drm_encoder_mask(&out->encoder) : 0,
        .plane_mask = s->plane_routed ? drm_plane_mask(&out->primary) : 0,
    };
    out->crtc.state = &out->crtc_state;
    out->connector_state = (struct drm_connector_state){
        .connector = &out->connector, .best_encoder = out->connector.encoder,
        .crtc = out->encoder.crtc,
    };
    out->connector.state = &out->connector_state;
    out->primary_state = (struct drm_plane_state){
        .plane = &out->primary, .crtc = out->primary.crtc, .fb = out->primary.fb,
        .src_x = s->x << 16, .src_y = s->y << 16, .src_w = s->src_w, .src_h = s->src_h,
        .crtc_x = s->dst_x, .crtc_y = s->dst_y, .crtc_w = s->dst_w, .crtc_h = s->dst_h,
        .fb_damage_clips = s->damage_blob,
    };
    out->primary.state = &out->primary_state;
    if (!out->crtc.cursor) return;
    const struct svga_cursor_plane *c = &s->cursor;
    out->cursor_state = (struct drm_plane_state){
        .plane = &out->cursor, .crtc = out->cursor.crtc, .fb = out->cursor.fb,
        .src_x = c->src_x, .src_y = c->src_y, .src_w = c->src_w, .src_h = c->src_h,
        .crtc_x = c->x, .crtc_y = c->y, .crtc_w = c->width, .crtc_h = c->height,
        .hotspot_x = c->hot_x, .hotspot_y = c->hot_y,
    };
    out->cursor.state = &out->cursor_state;
    if (c->routed) out->crtc_state.plane_mask |= drm_plane_mask(&out->cursor);
}
