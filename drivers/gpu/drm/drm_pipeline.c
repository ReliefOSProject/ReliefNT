/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include "drm_internal.h"
#include <linux/slab.h>
#include <linux/dma-fence.h>
#include <linux/sprintf.h>
#include <reliefnt/text_stream.h>
#include <stdarg.h>

/* Names are diagnostic. Support the string and integer conversions used by
 * the display drivers and fail explicitly for unsupported conversions. */
static int object_name(char **out, const char *prefix, unsigned int index, const char *fmt, va_list args)
{
    char text[128];
    struct text_stream stream = {.buffer = text, .capacity = sizeof(text) - 1};
    if (!fmt) {
        text_string(&stream, prefix);
        text_string(&stream, "-");
        text_unsigned(&stream, index);
    }
    for (const char *p = fmt; p && *p; ++p) {
        if (*p != '%') {
            text_bytes(&stream, p, 1);
            continue;
        }
        switch (*++p) {
        case '%': text_bytes(&stream, p, 1); break;
        case 'u': text_unsigned(&stream, va_arg(args, unsigned int)); break;
        case 'd': case 'i': text_signed(&stream, va_arg(args, int)); break;
        case 's': text_string(&stream, va_arg(args, const char *)); break;
        default: return -EOPNOTSUPP;
        }
    }
    if (stream.written != stream.position) return -ENAMETOOLONG;
    text[stream.written] = 0;
    *out = kmemdup(text, stream.written + 1, GFP_KERNEL);
    return *out ? 0 : -ENOMEM;
}

static int make_name(char **out, const char *prefix, unsigned int index, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = object_name(out, prefix, index, fmt, args);
    va_end(args);
    return ret;
}

/* Masks describe indices, never object IDs. A partial teardown cannot
 * renumber surviving hardware or alias an index on subsequent registration. */
#define PIPELINE_INSERT(config, kind, count, item) do { \
    struct drm_##kind *other_item; \
    unsigned int available_indices = UINT32_MAX; \
    list_for_each_entry(other_item, &(config)->kind##_list, head) \
        available_indices &= ~(1U << other_item->index); \
    (item)->index = (unsigned int)__builtin_ctz(available_indices); \
    list_add_tail(&(item)->head, &(config)->kind##_list); \
    ++(config)->count; \
} while (0)

#define PIPELINE_REMOVE(config, kind, count, item) do { \
    list_del_init(&(item)->head); \
    --(config)->count; \
    drm_mode_object_unregister((item)->dev, &(item)->base); \
    kfree((item)->name); \
} while (0)

int drm_universal_plane_init(struct drm_device *dev, struct drm_plane *plane,
                             uint32_t possible_crtcs, const struct drm_plane_funcs *funcs,
                             const uint32_t *formats, unsigned int format_count,
                             const uint64_t *modifiers, enum drm_plane_type type,
                             const char *name, ...)
{
    if (!dev || !dev->mode_config.property_list.next || dev->mode_config.num_total_plane >= 32 ||
        !plane || plane->dev || !funcs || !formats || !format_count || format_count > 64 ||
        (unsigned)type > DRM_PLANE_TYPE_CURSOR)
        return -EINVAL;
    static const uint64_t linear[] = {DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID};
    if (!modifiers && !dev->mode_config.fb_modifiers_not_supported) modifiers = linear;
    unsigned int count = 0;
    if (modifiers)
        while (modifiers[count] != DRM_FORMAT_MOD_INVALID) ++count;
    va_list args;
    va_start(args, name);
    int ret = object_name(&plane->name, "plane", dev->mode_config.num_total_plane, name, args);
    va_end(args);
    if (ret) return ret;
    plane->format_types = kmemdup(formats, format_count * sizeof(*formats), GFP_KERNEL);
    plane->modifiers = count ? kmemdup(modifiers, count * sizeof(*modifiers), GFP_KERNEL) : NULL;
    ret = -ENOMEM;
    if (!plane->format_types || (count && !plane->modifiers)) goto fail;
    ret = drm_mode_object_add(dev, &plane->base, DRM_MODE_OBJECT_PLANE);
    if (ret) goto fail;
    plane->dev = dev;
    plane->type = type;
    plane->funcs = funcs;
    plane->possible_crtcs = possible_crtcs;
    plane->format_count = format_count;
    plane->modifier_count = count;
    plane->base.properties = &plane->properties;
    struct drm_mode_config *cfg = &dev->mode_config;
    drm_object_attach_property(&plane->base, cfg->plane_type_property, type);
    if (drm_core_check_feature(dev, DRIVER_ATOMIC)) {
        drm_object_attach_property(&plane->base, cfg->prop_in_fence_fd, (uint64_t)-1);
        struct drm_property *props[] = {
            cfg->prop_fb_id, cfg->prop_crtc_id, cfg->prop_crtc_x, cfg->prop_crtc_y,
            cfg->prop_crtc_w, cfg->prop_crtc_h, cfg->prop_src_x, cfg->prop_src_y,
            cfg->prop_src_w, cfg->prop_src_h,
        };
        for (unsigned int i = 0; i < sizeof(props) / sizeof(props[0]); ++i)
            drm_object_attach_property(&plane->base, props[i], 0);
    }
    if (type == DRM_PLANE_TYPE_CURSOR && drm_core_check_feature(dev, DRIVER_CURSOR_HOTSPOT)) {
        plane->hotspot_x_property = drm_property_create_signed_range(dev, 0, "HOTSPOT_X",
                                                                    INT32_MIN, INT32_MAX);
        plane->hotspot_y_property = drm_property_create_signed_range(dev, 0, "HOTSPOT_Y",
                                                                    INT32_MIN, INT32_MAX);
        if (!plane->hotspot_x_property || !plane->hotspot_y_property) {
            drm_property_destroy(dev, plane->hotspot_x_property);
            drm_property_destroy(dev, plane->hotspot_y_property);
            drm_mode_object_unregister(dev, &plane->base);
            ret = -ENOMEM;
            goto fail;
        }
        drm_object_attach_property(&plane->base, plane->hotspot_x_property, 0);
        drm_object_attach_property(&plane->base, plane->hotspot_y_property, 0);
    }
    drm_modeset_lock_init(&plane->mutex);
    PIPELINE_INSERT(cfg, plane, num_total_plane, plane);
    return 0;
fail:
    kfree(plane->modifiers);
    kfree(plane->format_types);
    kfree(plane->name);
    plane->modifiers = NULL;
    plane->format_types = NULL;
    plane->name = NULL;
    return ret;
}
EXPORT_SYMBOL(drm_universal_plane_init);

bool drm_plane_has_format(struct drm_plane *plane, uint32_t format, uint64_t modifier)
{
    unsigned i = 0;
    while (i < plane->format_count && plane->format_types[i] != format) ++i;
    if (i == plane->format_count) return false;
    if (plane->funcs->format_mod_supported)
        return plane->funcs->format_mod_supported(plane, format, modifier);
    for (i = 0; i < plane->modifier_count; ++i)
        if (plane->modifiers[i] == modifier) return true;
    return !plane->modifier_count;
}
EXPORT_SYMBOL(drm_plane_has_format);

bool drm_any_plane_has_format(struct drm_device *dev, uint32_t format, uint64_t modifier)
{
    struct drm_plane *plane;
    drm_for_each_plane(plane, dev)
        if (drm_plane_has_format(plane, format, modifier)) return true;
    return false;
}
EXPORT_SYMBOL(drm_any_plane_has_format);

void drm_plane_cleanup(struct drm_plane *plane)
{
    if (!plane || !plane->dev) return;
    if (plane->state && plane->funcs->atomic_destroy_state)
        plane->funcs->atomic_destroy_state(plane, plane->state);
    plane->state = NULL;
    struct drm_crtc *crtc;
    drm_for_each_crtc(crtc, plane->dev) {
        if (crtc->primary == plane) crtc->primary = NULL;
        if (crtc->cursor == plane) crtc->cursor = NULL;
    }
    if (plane->owns_fb && plane->fb) drm_framebuffer_put(plane->fb);
    drm_modeset_lock_fini(&plane->mutex);
    PIPELINE_REMOVE(&plane->dev->mode_config, plane, num_total_plane, plane);
    kfree(plane->format_types);
    kfree(plane->modifiers);
    *plane = (struct drm_plane){0};
}
EXPORT_SYMBOL(drm_plane_cleanup);

int drm_crtc_init_with_planes(struct drm_device *dev, struct drm_crtc *crtc,
                              struct drm_plane *primary, struct drm_plane *cursor,
                              const struct drm_crtc_funcs *funcs, const char *name, ...)
{
    if (!dev || !dev->mode_config.property_list.next || dev->mode_config.num_crtc >= 32 ||
        !crtc || crtc->dev || !funcs ||
        (primary && (primary->dev != dev || primary->type != DRM_PLANE_TYPE_PRIMARY)) ||
        (cursor && (cursor->dev != dev || cursor->type != DRM_PLANE_TYPE_CURSOR)))
        return -EINVAL;
    va_list args;
    va_start(args, name);
    int ret = object_name(&crtc->name, "crtc", dev->mode_config.num_crtc, name, args);
    va_end(args);
    if (ret) return ret;
    ret = drm_mode_object_add(dev, &crtc->base, DRM_MODE_OBJECT_CRTC);
    if (ret) {
        kfree(crtc->name);
        crtc->name = NULL;
        return ret;
    }
    crtc->base.properties = &crtc->properties;
    crtc->dev = dev;
    crtc->fence_context = dma_fence_context_alloc(1);
    spin_lock_init(&crtc->fence_lock);
    snprintf(crtc->timeline_name, sizeof(crtc->timeline_name), "CRTC:%d-%s", crtc->base.id, crtc->name);
    spin_lock_init(&crtc->commit_lock);
    INIT_LIST_HEAD(&crtc->commit_list);
    crtc->funcs = funcs;
    crtc->primary = primary;
    crtc->cursor = cursor;
    drm_modeset_lock_init(&crtc->mutex);
    PIPELINE_INSERT(&dev->mode_config, crtc, num_crtc, crtc);
    if (drm_core_check_feature(dev, DRIVER_ATOMIC)) {
        drm_object_attach_property(&crtc->base, dev->mode_config.prop_active, 0);
        drm_object_attach_property(&crtc->base, dev->mode_config.prop_mode_id, 0);
        drm_object_attach_property(&crtc->base, dev->mode_config.prop_out_fence_ptr, 0);
    }
    if (primary && !primary->possible_crtcs) primary->possible_crtcs = drm_crtc_mask(crtc);
    if (cursor && !cursor->possible_crtcs) cursor->possible_crtcs = drm_crtc_mask(crtc);
    return 0;
}
EXPORT_SYMBOL(drm_crtc_init_with_planes);

void drm_crtc_cleanup(struct drm_crtc *crtc)
{
    if (!crtc || !crtc->dev) return;
    if (crtc->state && crtc->funcs->atomic_destroy_state)
        crtc->funcs->atomic_destroy_state(crtc, crtc->state);
    crtc->state = NULL;
    struct drm_plane *plane;
    struct drm_encoder *encoder;
    drm_for_each_plane(plane, crtc->dev) {
        if (plane->crtc == crtc) plane->crtc = NULL;
        plane->possible_crtcs &= ~drm_crtc_mask(crtc);
    }
    drm_for_each_encoder(encoder, crtc->dev) {
        if (encoder->crtc == crtc) encoder->crtc = NULL;
        encoder->possible_crtcs &= ~drm_crtc_mask(crtc);
    }
    kfree(crtc->gamma_store);
    drm_modeset_lock_fini(&crtc->mutex);
    PIPELINE_REMOVE(&crtc->dev->mode_config, crtc, num_crtc, crtc);
    *crtc = (struct drm_crtc){0};
}
EXPORT_SYMBOL(drm_crtc_cleanup);

int drm_encoder_init(struct drm_device *dev, struct drm_encoder *encoder,
                     const struct drm_encoder_funcs *funcs, int encoder_type, const char *name, ...)
{
    if (!dev || !dev->mode_config.property_list.next || dev->mode_config.num_encoder >= 32 ||
        !encoder || encoder->dev || !funcs || (unsigned)encoder_type > DRM_MODE_ENCODER_DPI)
        return -EINVAL;
    va_list args;
    va_start(args, name);
    int ret = object_name(&encoder->name, "encoder", dev->mode_config.num_encoder, name, args);
    va_end(args);
    if (ret) return ret;
    ret = drm_mode_object_add(dev, &encoder->base, DRM_MODE_OBJECT_ENCODER);
    if (ret) {
        kfree(encoder->name);
        encoder->name = NULL;
        return ret;
    }
    encoder->encoder_type = encoder_type;
    encoder->dev = dev;
    encoder->funcs = funcs;
    PIPELINE_INSERT(&dev->mode_config, encoder, num_encoder, encoder);
    return 0;
}
EXPORT_SYMBOL(drm_encoder_init);

void drm_encoder_cleanup(struct drm_encoder *encoder)
{
    if (!encoder || !encoder->dev) return;
    struct drm_mode_config *config = &encoder->dev->mode_config;
    struct drm_connector *conn;
    list_for_each_entry(conn, &config->connector_list, head) {
        if (conn->encoder == encoder) conn->encoder = NULL;
        conn->possible_encoders &= ~drm_encoder_mask(encoder);
    }
    struct drm_encoder *other;
    list_for_each_entry(other, &config->encoder_list, head)
        other->possible_clones &= ~drm_encoder_mask(encoder);
    PIPELINE_REMOVE(config, encoder, num_encoder, encoder);
    *encoder = (struct drm_encoder){0};
}
EXPORT_SYMBOL(drm_encoder_cleanup);

int drm_connector_init(struct drm_device *dev, struct drm_connector *conn,
                       const struct drm_connector_funcs *funcs, int type)
{
    static const char *const names[] = {
        "Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS",
        "Component", "DIN", "DP", "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI",
        "DPI", "Writeback", "SPI", "USB",
    };
    if (!dev || !dev->mode_config.property_list.next || dev->mode_config.num_connector >= 32 ||
        !conn || conn->dev || !funcs || !funcs->fill_modes ||
        (unsigned int)type >= sizeof(names) / sizeof(names[0]))
        return -EINVAL;
    uint32_t available = UINT32_MAX;
    struct drm_connector *it;
    list_for_each_entry(it, &dev->mode_config.connector_list, head)
        if (it->connector_type == type) available &= ~(1U << (it->connector_type_id - 1));
    int number = __builtin_ctz(available) + 1;
    int ret = make_name(&conn->name, names[type], number, NULL);
    if (ret) return ret;
    ret = drm_mode_object_add(dev, &conn->base, DRM_MODE_OBJECT_CONNECTOR);
    if (ret) {
        kfree(conn->name);
        conn->name = NULL;
        return ret;
    }
    conn->base.properties = &conn->properties;
    conn->dev = dev;
    conn->funcs = funcs;
    conn->connector_type = type;
    conn->connector_type_id = number;
    conn->status = connector_status_unknown;
    conn->dpms = DRM_MODE_DPMS_OFF;
    INIT_LIST_HEAD(&conn->modes);
    INIT_LIST_HEAD(&conn->probed_modes);
    conn->display_info.subpixel_order = 1;
    struct drm_mode_config *cfg = &dev->mode_config;
    if (type != DRM_MODE_CONNECTOR_VIRTUAL && type != DRM_MODE_CONNECTOR_WRITEBACK)
        drm_connector_attach_edid_property(conn);
    drm_object_attach_property(&conn->base, cfg->dpms_property, conn->dpms);
    drm_object_attach_property(&conn->base, cfg->link_status_property, DRM_MODE_LINK_STATUS_GOOD);
    drm_object_attach_property(&conn->base, cfg->non_desktop_property, 0);
    drm_object_attach_property(&conn->base, cfg->tile_property, 0);
    if (drm_core_check_feature(dev, DRIVER_ATOMIC))
        drm_object_attach_property(&conn->base, cfg->prop_crtc_id, 0);
    spin_lock(&cfg->connector_list_lock);
    PIPELINE_INSERT(cfg, connector, num_connector, conn);
    spin_unlock(&cfg->connector_list_lock);
    return 0;
}
EXPORT_SYMBOL(drm_connector_init);

void drm_connector_cleanup(struct drm_connector *conn)
{
    if (!conn || !conn->dev) return;
    if (conn->state && conn->funcs->atomic_destroy_state)
        conn->funcs->atomic_destroy_state(conn, conn->state);
    conn->state = NULL;
    drm_connector_unregister(conn);
    drm_modes_destroy_list(conn->dev, &conn->probed_modes);
    drm_modes_destroy_list(conn->dev, &conn->modes);
    drm_property_blob_put(conn->edid_blob_ptr);
    struct drm_mode_config *cfg = &conn->dev->mode_config;
    spin_lock(&cfg->connector_list_lock);
    list_del_init(&conn->head);
    --cfg->num_connector;
    spin_unlock(&cfg->connector_list_lock);
    drm_mode_object_unregister(conn->dev, &conn->base);
    kfree(conn->name);
    *conn = (struct drm_connector){0};
}
EXPORT_SYMBOL(drm_connector_cleanup);
