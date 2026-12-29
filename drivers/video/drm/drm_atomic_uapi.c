/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"

/* Slot order preserves the existing SVGA object IDs. The dispatch below
 * uses property identity and works equally with dynamically allocated IDs. */
static const struct drm_kms_property standard_properties[] = {
    {.name = "ACTIVE", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {0, 1}},
    {.name = "MODE_ID", .flags = DRM_MODE_PROP_BLOB | DRM_MODE_PROP_ATOMIC,
     .count = 0, .values = {0}},
    {.name = "CRTC_ID", .flags = DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC,
     .count = 1, .values = {DRM_MODE_OBJECT_CRTC}},
    {.name = "CRTC_ID", .flags = DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC,
     .count = 1, .values = {DRM_MODE_OBJECT_CRTC}},
    {.name = "FB_ID", .flags = DRM_MODE_PROP_OBJECT | DRM_MODE_PROP_ATOMIC,
     .count = 1, .values = {DRM_MODE_OBJECT_FB}},
    {.name = "SRC_X", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {0, UINT32_MAX}},
    {.name = "SRC_Y", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {0, UINT32_MAX}},
    {.name = "SRC_W", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {0, UINT32_MAX}},
    {.name = "SRC_H", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {0, UINT32_MAX}},
    {.name = "CRTC_X", .flags = DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {INT32_MIN, INT32_MAX}},
    {.name = "CRTC_Y", .flags = DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {INT32_MIN, INT32_MAX}},
    {.name = "CRTC_W", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {0, INT32_MAX}},
    {.name = "CRTC_H", .flags = DRM_MODE_PROP_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {0, INT32_MAX}},
    {.name = "FB_DAMAGE_CLIPS", .flags = DRM_MODE_PROP_BLOB | DRM_MODE_PROP_ATOMIC,
     .count = 0, .values = {0}},
    {.name = "HOTSPOT_X", .flags = DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {INT32_MIN, INT32_MAX}},
    {.name = "HOTSPOT_Y", .flags = DRM_MODE_PROP_SIGNED_RANGE | DRM_MODE_PROP_ATOMIC,
     .count = 2, .values = {INT32_MIN, INT32_MAX}},
};

int drm_kms_atomic_properties_init(struct drm_device *dev, uint32_t first_id)
{
    struct drm_mode_config *cfg = &dev->mode_config;
    struct drm_property *hot_x = NULL, *hot_y = NULL;
    struct drm_property **slots[] = {
        &cfg->prop_active, &cfg->prop_mode_id, &cfg->prop_connector_crtc_id,
        &cfg->prop_crtc_id, &cfg->prop_fb_id,
        &cfg->prop_src_x, &cfg->prop_src_y, &cfg->prop_src_w, &cfg->prop_src_h,
        &cfg->prop_crtc_x, &cfg->prop_crtc_y, &cfg->prop_crtc_w, &cfg->prop_crtc_h,
        &cfg->prop_fb_damage_clips, &hot_x, &hot_y,
    };
    enum { count = sizeof(standard_properties) / sizeof(standard_properties[0]) };
    _Static_assert(count == sizeof(slots) / sizeof(slots[0]), "atomic property slots");
    if (cfg->prop_active || first_id > UINT32_MAX - (count - 1)) return -EINVAL;
    for (unsigned i = 0; i < count; ++i) {
        struct drm_kms_property spec = standard_properties[i];
        if (first_id) spec.id = first_id + i;
        int ret = drm_kms_property_create(dev, &spec, slots[i]);
        if (ret) return ret;
    }
    struct drm_crtc *crtc;
    drm_for_each_crtc(crtc, dev) {
        drm_object_attach_property(&crtc->base, cfg->prop_active, 0);
        drm_object_attach_property(&crtc->base, cfg->prop_mode_id, 0);
    }
    for (struct drm_connector *conn = cfg->connector_list; conn; conn = conn->next)
        drm_object_attach_property(&conn->base, cfg->prop_connector_crtc_id, 0);
    struct drm_plane *plane;
    drm_for_each_plane(plane, dev) {
        struct drm_property *props[] = {
            cfg->prop_crtc_id, cfg->prop_fb_id, cfg->prop_src_x, cfg->prop_src_y,
            cfg->prop_src_w, cfg->prop_src_h, cfg->prop_crtc_x, cfg->prop_crtc_y,
            cfg->prop_crtc_w, cfg->prop_crtc_h,
        };
        for (unsigned i = 0; i < sizeof(props) / sizeof(*props); ++i)
            drm_object_attach_property(&plane->base, props[i], 0);
        if (plane->type == DRM_PLANE_TYPE_CURSOR) {
            plane->hotspot_x_property = hot_x;
            plane->hotspot_y_property = hot_y;
            drm_object_attach_property(&plane->base, hot_x, 0);
            drm_object_attach_property(&plane->base, hot_y, 0);
        } else {
            drm_object_attach_property(&plane->base, cfg->prop_fb_damage_clips, 0);
        }
    }
    return 0;
}

static int set_plane_property(struct drm_plane_state *s, struct drm_property *p,
                              uint64_t v, struct drm_mode_object *ref)
{
    struct drm_mode_config *cfg = &s->plane->dev->mode_config;
    if (p == cfg->prop_crtc_id)
        return drm_atomic_set_crtc_for_plane(s, (struct drm_crtc *)ref);
    if (p == cfg->prop_fb_id) {
        drm_atomic_set_fb_for_plane(s, (struct drm_framebuffer *)ref);
    } else if (p == cfg->prop_fb_damage_clips) {
        struct drm_property_blob *blob = (struct drm_property_blob *)ref;
        if (blob && blob->length % sizeof(struct drm_mode_rect)) return -EINVAL;
        drm_property_replace_blob(&s->fb_damage_clips, blob);
    } else if (p == cfg->prop_src_x) s->src_x = v;
    else if (p == cfg->prop_src_y) s->src_y = v;
    else if (p == cfg->prop_src_w) s->src_w = v;
    else if (p == cfg->prop_src_h) s->src_h = v;
    else if (p == cfg->prop_crtc_x) s->crtc_x = (int32_t)v;
    else if (p == cfg->prop_crtc_y) s->crtc_y = (int32_t)v;
    else if (p == cfg->prop_crtc_w) s->crtc_w = v;
    else if (p == cfg->prop_crtc_h) s->crtc_h = v;
    else if (p == s->plane->hotspot_x_property) s->hotspot_x = (int32_t)v;
    else if (p == s->plane->hotspot_y_property) s->hotspot_y = (int32_t)v;
    else return -EINVAL;
    return 0;
}

/* The temporary reference validates the property's declared type. The
 * typed state owns a separate reference even when a later write replaces it. */
int drm_atomic_import_property(struct drm_atomic_state *state, struct drm_mode_object *obj,
                               struct drm_property *p, uint64_t value)
{
    struct drm_mode_config *cfg = &state->dev->mode_config;
    struct drm_mode_object *ref;
    if (!drm_property_change_valid_get(p, value, &ref)) return -EINVAL;
    int ret = -EINVAL;
    switch (obj->type) {
    case DRM_MODE_OBJECT_CRTC: {
        struct drm_crtc *crtc = (struct drm_crtc *)obj;
        struct drm_crtc_state *s = drm_atomic_get_crtc_state(state, crtc);
        if (IS_ERR(s)) {
            ret = PTR_ERR(s);
            break;
        }
        state->explicit_crtcs |= drm_crtc_mask(crtc);
        if (p == cfg->prop_mode_id)
            ret = drm_atomic_set_mode_prop_for_crtc(s, (struct drm_property_blob *)ref);
        else if (p == cfg->prop_active) {
            s->active = value;
            s->active_changed = s->active != drm_atomic_get_old_crtc_state(state, crtc)->active;
            ret = 0;
        }
        break;
    }
    case DRM_MODE_OBJECT_PLANE: {
        struct drm_plane_state *s = drm_atomic_get_plane_state(state, (struct drm_plane *)obj);
        ret = IS_ERR(s) ? PTR_ERR(s) : set_plane_property(s, p, value, ref);
        break;
    }
    case DRM_MODE_OBJECT_CONNECTOR: {
        if (p != cfg->prop_connector_crtc_id && p != cfg->prop_crtc_id) break;
        struct drm_connector_state *s = drm_atomic_get_connector_state(state, (struct drm_connector *)obj);
        ret = IS_ERR(s) ? PTR_ERR(s) : drm_atomic_set_crtc_for_connector(s, (struct drm_crtc *)ref);
        break;
    }
    }
    drm_property_change_valid_put(p, ref);
    return ret;
}

void drm_atomic_readout_properties(struct drm_device *dev)
{
    const struct drm_mode_config *cfg = &dev->mode_config;
    struct drm_crtc *crtc;
    drm_for_each_crtc(crtc, dev) {
        const struct drm_crtc_state *s = crtc->state;
        if (!s) continue;
        drm_object_property_set_value(&crtc->base, cfg->prop_active, s->active);
        drm_object_property_set_value(&crtc->base, cfg->prop_mode_id,
                                      s->mode_blob ? s->mode_blob->base.id : 0);
    }
    for (struct drm_connector *c = cfg->connector_list; c; c = c->next) {
        if (!c->state) continue;
        drm_object_property_set_value(&c->base, cfg->prop_connector_crtc_id,
                                      c->state->crtc ? c->state->crtc->base.id : 0);
    }
    struct drm_plane *plane;
    drm_for_each_plane(plane, dev) {
        const struct drm_plane_state *s = plane->state;
        if (!s) continue;
        struct drm_mode_object *obj = &plane->base;
        drm_object_property_set_value(obj, cfg->prop_crtc_id, s->crtc ? s->crtc->base.id : 0);
        drm_object_property_set_value(obj, cfg->prop_fb_id, s->fb ? s->fb->base.id : 0);
        drm_object_property_set_value(obj, cfg->prop_src_x, s->src_x);
        drm_object_property_set_value(obj, cfg->prop_src_y, s->src_y);
        drm_object_property_set_value(obj, cfg->prop_src_w, s->src_w);
        drm_object_property_set_value(obj, cfg->prop_src_h, s->src_h);
        drm_object_property_set_value(obj, cfg->prop_crtc_x, (int64_t)s->crtc_x);
        drm_object_property_set_value(obj, cfg->prop_crtc_y, (int64_t)s->crtc_y);
        drm_object_property_set_value(obj, cfg->prop_crtc_w, s->crtc_w);
        drm_object_property_set_value(obj, cfg->prop_crtc_h, s->crtc_h);
        if (plane->type == DRM_PLANE_TYPE_CURSOR) {
            drm_object_property_set_value(obj, plane->hotspot_x_property, (int64_t)s->hotspot_x);
            drm_object_property_set_value(obj, plane->hotspot_y_property, (int64_t)s->hotspot_y);
        } else {
            drm_object_property_set_value(obj, cfg->prop_fb_damage_clips,
                                          s->fb_damage_clips ? s->fb_damage_clips->base.id : 0);
        }
    }
}
