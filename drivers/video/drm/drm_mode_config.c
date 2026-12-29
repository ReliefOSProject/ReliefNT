/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/slab.h>
#include <linux/export.h>
#include <drm/drm_managed.h>

static struct drm_mode_object **object_slot(struct drm_device *dev, uint32_t id)
{
    struct drm_mode_config *config = &dev->mode_config;
    size_t buckets = sizeof(config->objects) / sizeof(config->objects[0]);
    struct drm_mode_object **slot = &config->objects[id % buckets];
    while (*slot && (*slot)->id != id)
        slot = &(*slot)->next;
    return slot;
}

/* A zero requested ID allocates in the device namespace. Never recycle a
 * live ID, even if a driver registered its own ID in the dynamic range. */
int drm_mode_object_register(struct drm_device *dev, struct drm_mode_object *obj,
                             uint32_t id, uint32_t type, void (*release)(struct drm_mode_object *))
{
    if (!dev || !obj || !type || obj->dev)
        return -EINVAL;
    if (!id) {
        uint32_t *next = &dev->mode_config.next_id;
        do {
            if (!*next)
                return -ENOSPC;
            id = (*next)++;
        } while (*object_slot(dev, id));
    }
    struct drm_mode_object **slot = object_slot(dev, id);
    if (*slot)
        return -EEXIST;
    obj->dev = dev;
    obj->id = id;
    obj->type = type;
    obj->free_cb = release;
    if (release)
        kref_init(&obj->refcount);
    obj->next = NULL;
    *slot = obj;
    return 0;
}

void drm_mode_object_unregister(struct drm_device *dev, struct drm_mode_object *obj)
{
    if (!dev || !obj || obj->dev != dev || !obj->id) return;
    struct drm_mode_object **slot = object_slot(dev, obj->id);
    if (*slot != obj) return;
    *slot = obj->next;
    obj->next = NULL;
    obj->id = 0;
}

void drm_mode_object_get(struct drm_mode_object *obj)
{
    if (obj && obj->free_cb)
        kref_get(&obj->refcount);
}

static void mode_object_release(struct kref *ref)
{
    struct drm_mode_object *obj = container_of(ref, struct drm_mode_object, refcount);
    drm_mode_object_unregister(obj->dev, obj);
    obj->free_cb(obj);
}

void drm_mode_object_put(struct drm_mode_object *obj)
{
    if (obj && obj->free_cb)
        kref_put(&obj->refcount, mode_object_release);
}

struct drm_mode_object *drm_kms_lookup(struct drm_device *dev, struct drm_file *file,
                                       uint32_t id, uint32_t type)
{
    if (!dev || !id || (file && (file->device != dev || drm_is_render_client(file))))
        return NULL;
    struct drm_mode_object *obj = *object_slot(dev, id);
    if (!obj || (type != DRM_MODE_OBJECT_ANY && type != obj->type))
        return NULL;
    return obj;
}

struct drm_mode_object *drm_mode_object_find(struct drm_device *dev, struct drm_file *file,
                                             uint32_t id, uint32_t type)
{
    struct drm_mode_object *obj = drm_kms_lookup(dev, file, id, type);
    drm_mode_object_get(obj);
    return obj;
}

int drm_mode_config_init(struct drm_device *dev)
{
    if (!dev || dev->mode_config.next_id)
        return -EINVAL;
    dev->mode_config = (struct drm_mode_config){
        .min_width = 1, .min_height = 1, .next_id = 0x10000,
        .fb_modifiers_not_supported = true,
    };
    INIT_LIST_HEAD(&dev->mode_config.property_list);
    return 0;
}

static void drm_modeset_release(struct drm_device *dev, void *unused)
{
    (void)unused;
    if (dev->mode_config.next_id) drm_mode_config_cleanup(dev);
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
    for (struct drm_connector *c = dev->mode_config.connector_list; c; c = c->next)
        if (c->funcs->reset) c->funcs->reset(c);
}

/* A driver's destroy callback performs the matching cleanup and may free
 * the enclosing object. Never follow a link through that object afterwards. */
void drm_mode_config_cleanup(struct drm_device *dev)
{
    struct drm_mode_config *config = &dev->mode_config;
    while (config->encoder_list) {
        struct drm_encoder *encoder = config->encoder_list;
        if (encoder->funcs->destroy) encoder->funcs->destroy(encoder);
        else drm_encoder_cleanup(encoder);
    }
    while (config->connector_list) {
        struct drm_connector *conn = config->connector_list;
        if (conn->funcs->destroy) conn->funcs->destroy(conn);
        else drm_connector_cleanup(conn);
    }
    while (config->plane_list) {
        struct drm_plane *plane = config->plane_list;
        if (plane->funcs->destroy) plane->funcs->destroy(plane);
        else drm_plane_cleanup(plane);
    }
    while (config->crtc_list) {
        struct drm_crtc *crtc = config->crtc_list;
        if (crtc->funcs->destroy) crtc->funcs->destroy(crtc);
        else drm_crtc_cleanup(crtc);
    }
    while (config->property_list.next && !list_empty(&config->property_list))
        drm_property_destroy(dev, list_first_entry(&config->property_list, struct drm_property, head));
    kfree(config->outputs);
    *config = (struct drm_mode_config){0};
}

int drm_connector_attach_encoder(struct drm_connector *connector, struct drm_encoder *encoder)
{
    if (!connector || connector->encoder || !encoder || !encoder->dev || connector->dev != encoder->dev ||
        encoder->index >= 32)
        return -EINVAL;
    connector->possible_encoders |= drm_encoder_mask(encoder);
    return 0;
}

/* Hardware indices, object IDs and bit masks are distinct. The two passes
 * keep primary planes before cursors in the enumeration and mask order. */
int drm_kms_init_outputs(struct drm_device *dev, const struct drm_kms_layout *layout)
{
    struct drm_mode_config *config = &dev->mode_config;
    if (!layout || config->outputs || !config->next_id ||
        !layout->connector_funcs || !layout->connector_funcs->fill_modes ||
        !layout->crtc_id || !layout->encoder_id || !layout->connector_id ||
        !layout->primary_id || !layout->type_id || layout->count > (layout->cursor_id ? 16u : 32u))
        return -EINVAL;
    if (!layout->count)
        return 0;
    uint32_t last = layout->count - 1;
    if (layout->crtc_id > UINT32_MAX - last || layout->encoder_id > UINT32_MAX - last ||
        layout->connector_id > UINT32_MAX - last || layout->primary_id > UINT32_MAX - last ||
        layout->cursor_id > UINT32_MAX - last)
        return -EINVAL;

    config->outputs = kcalloc(layout->count, sizeof(*config->outputs), GFP_KERNEL);
    if (!config->outputs)
        return -ENOMEM;
    int ret = drm_plane_type_property_init(dev, layout->type_id);
    if (ret) return ret;
    static const struct drm_plane_funcs planes = {.destroy = drm_plane_cleanup};
    static const struct drm_crtc_funcs crtcs = {.destroy = drm_crtc_cleanup};
    static const struct drm_encoder_funcs encoders = {.destroy = drm_encoder_cleanup};
    const struct drm_crtc_funcs *crtc_funcs = layout->crtc_funcs ? layout->crtc_funcs : &crtcs;
    const struct drm_plane_funcs *primary_funcs = layout->primary_funcs ? layout->primary_funcs : &planes;
    const struct drm_plane_funcs *cursor_funcs = layout->cursor_funcs ? layout->cursor_funcs : &planes;
    static const uint32_t formats[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888};

    /* Reserve legacy IDs only at the hardware boundary. Generic drivers
     * zero their objects and obtain IDs from the device namespace. */
    for (unsigned i = 0; i < layout->count; ++i) {
        struct drm_plane *primary = &config->outputs[i].primary;
        primary->base.id = layout->primary_id + i;
        ret = drm_universal_plane_init(dev, primary, 0, primary_funcs, formats, 2, NULL,
                                       DRM_PLANE_TYPE_PRIMARY, NULL);
        if (ret) return ret;
    }
    for (unsigned i = 0; i < layout->count; ++i) {
        struct drm_kms_output *out = &config->outputs[i];
        struct drm_plane *cursor = layout->cursor_id ? &out->cursor : NULL;
        if (cursor) {
            cursor->base.id = layout->cursor_id + i;
            ret = drm_universal_plane_init(dev, cursor, 0, cursor_funcs, formats + 1, 1, NULL,
                                           DRM_PLANE_TYPE_CURSOR, NULL);
            if (ret) return ret;
        }
        out->crtc.base.id = layout->crtc_id + i;
        ret = drm_crtc_init_with_planes(dev, &out->crtc, &out->primary, cursor, crtc_funcs, NULL);
        if (ret) return ret;
        out->encoder.base.id = layout->encoder_id + i;
        ret = drm_encoder_init(dev, &out->encoder, &encoders, layout->encoder_type, NULL);
        if (ret) return ret;
        out->encoder.possible_crtcs = drm_crtc_mask(&out->crtc);
        out->encoder.possible_clones = drm_encoder_mask(&out->encoder);
        out->connector.base.id = layout->connector_id + i;
        ret = drm_connector_init(dev, &out->connector, layout->connector_funcs, layout->connector_type);
        if (ret) return ret;
        drm_connector_helper_add(&out->connector, layout->connector_helpers);
        ret = drm_connector_attach_encoder(&out->connector, &out->encoder);
        if (ret) return ret;
    }
    return 0;
}
