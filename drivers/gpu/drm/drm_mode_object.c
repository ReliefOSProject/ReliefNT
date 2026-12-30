/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/export.h>

/** @brief Reserve an ID before publishing an initialized modeset object. */
int __drm_mode_object_add(struct drm_device *dev, struct drm_mode_object *obj,
                          u32 type, bool publish, void (*release)(struct kref *))
{
    if (!dev || !obj || !type || obj->id) return -EINVAL;
    struct drm_mode_config *config = &dev->mode_config;
    mutex_lock(&config->idr_mutex);
    int id = idr_alloc(&config->object_idr, publish ? obj : NULL, 1, 0, GFP_KERNEL);
    if (id >= 0) {
        obj->id = id;
        obj->type = type;
        obj->free_cb = release;
        if (release) kref_init(&obj->refcount);
    }
    mutex_unlock(&config->idr_mutex);
    return id < 0 ? id : 0;
}

int drm_mode_object_add(struct drm_device *dev, struct drm_mode_object *obj, u32 type)
{
    return __drm_mode_object_add(dev, obj, type, true, NULL);
}

void drm_mode_object_register(struct drm_device *dev, struct drm_mode_object *obj)
{
    mutex_lock(&dev->mode_config.idr_mutex);
    idr_replace(&dev->mode_config.object_idr, obj, obj->id);
    mutex_unlock(&dev->mode_config.idr_mutex);
}

void drm_mode_object_unregister(struct drm_device *dev, struct drm_mode_object *obj)
{
    if (!dev || !obj) return;
    mutex_lock(&dev->mode_config.idr_mutex);
    if (obj->id) {
        idr_remove(&dev->mode_config.object_idr, obj->id);
        obj->id = 0;
    }
    mutex_unlock(&dev->mode_config.idr_mutex);
}

/** @brief Pin a dynamic object while its ID still names it, never after final put. */
bool drm_mode_object_lease_required(u32 type)
{
    return type == DRM_MODE_OBJECT_CRTC || type == DRM_MODE_OBJECT_CONNECTOR ||
           type == DRM_MODE_OBJECT_PLANE;
}

struct drm_mode_object *drm_mode_object_find(struct drm_device *dev, struct drm_file *file,
                                             u32 id, u32 type)
{
    if (!dev || !id || (file && (file->minor->dev != dev || drm_is_render_client(file))))
        return NULL;
    mutex_lock(&dev->mode_config.idr_mutex);
    struct drm_mode_object *obj = idr_find(&dev->mode_config.object_idr, id);
    if (obj && (obj->id != id || (type != DRM_MODE_OBJECT_ANY && obj->type != type)))
        obj = NULL;
    if (obj && drm_mode_object_lease_required(obj->type) && !_drm_lease_held(file, id))
        obj = NULL;
    if (obj && obj->free_cb && !kref_get_unless_zero(&obj->refcount)) obj = NULL;
    mutex_unlock(&dev->mode_config.idr_mutex);
    return obj;
}
EXPORT_SYMBOL(drm_mode_object_find);

void drm_mode_object_get(struct drm_mode_object *obj)
{
    if (obj && obj->free_cb) kref_get(&obj->refcount);
}
EXPORT_SYMBOL(drm_mode_object_get);

void drm_mode_object_put(struct drm_mode_object *obj)
{
    if (obj && obj->free_cb) kref_put(&obj->refcount, obj->free_cb);
}
EXPORT_SYMBOL(drm_mode_object_put);

/** @brief Convert a legacy connector power transition into an atomic CRTC update. */
static int drm_atomic_connector_commit_dpms(struct drm_atomic_state *state,
                                             struct drm_connector *conn, int mode)
{
    int saved = conn->dpms;
    conn->dpms = mode == DRM_MODE_DPMS_ON ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF;
    struct drm_crtc *crtc = conn->state ? conn->state->crtc : NULL;
    int ret = 0;
    if (crtc) {
        ret = drm_atomic_add_affected_connectors(state, crtc);
        if (ret) goto done;
        struct drm_crtc_state *cs = drm_atomic_get_crtc_state(state, crtc);
        if (IS_ERR(cs)) {
            ret = PTR_ERR(cs);
            goto done;
        }
        struct drm_connector *other;
        struct drm_connector_state *route;
        unsigned i;
        bool active = false;
        for_each_new_connector_in_state(state, other, route, i)
            if (route->crtc == crtc && other->dpms == DRM_MODE_DPMS_ON) active = true;
        cs->active_changed = cs->active != active;
        cs->active = active;
        ret = drm_atomic_commit(state);
    }
done:
    if (ret) conn->dpms = saved;
    else drm_object_property_set_value(&conn->base, state->dev->mode_config.dpms_property, conn->dpms);
    return ret;
}

static int set_property_atomic(struct drm_mode_object *obj, struct drm_file *file,
                               struct drm_property *prop, u64 value, struct drm_modeset_acquire_ctx *ctx)
{
    struct drm_atomic_state *state = drm_atomic_state_alloc(file->minor->dev);
    if (!state) return -ENOMEM;
    state->acquire_ctx = ctx;
    state->allow_modeset = true;
    int ret = -EINVAL;
    if (prop == state->dev->mode_config.dpms_property) {
        if (obj->type == DRM_MODE_OBJECT_CONNECTOR)
            ret = drm_atomic_connector_commit_dpms(state, obj_to_connector(obj), value);
    } else {
        ret = drm_atomic_set_property(state, file, obj, prop, value, false);
        if (!ret) ret = drm_atomic_commit(state);
    }
    drm_atomic_state_put(state);
    return ret;
}

int drm_mode_obj_set_property_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    const struct drm_mode_obj_set_property *arg = data;
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_object *obj = drm_mode_object_find(dev, file, arg->obj_id, arg->obj_type);
    if (!obj) return -ENOENT;
    struct drm_property *prop = drm_mode_obj_find_prop_id(obj, arg->prop_id);
    int ret = -EINVAL;
    if (prop && dev->mode_config.funcs->atomic_commit) {
        struct drm_modeset_acquire_ctx ctx;
        DRM_MODESET_LOCK_ALL_BEGIN(dev, ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE, ret);
        ret = set_property_atomic(obj, file, prop, arg->value, &ctx);
        DRM_MODESET_LOCK_ALL_END(dev, ctx, ret);
    }
    drm_mode_object_put(obj);
    return ret;
}

int drm_connector_property_set_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    const struct drm_mode_connector_set_property *arg = data;
    struct drm_mode_obj_set_property set = {
        .obj_id = arg->connector_id, .obj_type = DRM_MODE_OBJECT_CONNECTOR,
        .prop_id = arg->prop_id, .value = arg->value,
    };
    return drm_mode_obj_set_property_ioctl(dev, &set, file);
}
