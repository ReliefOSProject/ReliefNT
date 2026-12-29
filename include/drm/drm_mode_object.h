/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MODE_OBJECT_H
#define RELIEFNT_DRM_MODE_OBJECT_H
#include <linux/kref.h>
#include <drm/drm_mode.h>

struct drm_device;
struct drm_file;
struct drm_property;

#define DRM_OBJECT_MAX_PROPERTY 64
struct drm_object_properties {
    unsigned int count;
    struct drm_property *properties[DRM_OBJECT_MAX_PROPERTY];
    uint64_t values[DRM_OBJECT_MAX_PROPERTY];
};

/* The DRM execution owner serializes registry and reference changes. Static
 * display objects live until mode_config_cleanup. Dynamic objects leave the
 * registry before their final destructor runs. */
struct drm_mode_object {
    uint32_t id, type;
    struct drm_object_properties *properties;
    struct kref refcount;
    void (*free_cb)(struct drm_mode_object *object);
    struct drm_device *dev;
    struct drm_mode_object *next;
};

struct drm_mode_object *drm_mode_object_find(struct drm_device *dev,
                                             struct drm_file *file_priv,
                                             uint32_t id, uint32_t type);
void drm_mode_object_unregister(struct drm_device *dev, struct drm_mode_object *obj);
void drm_mode_object_get(struct drm_mode_object *obj);
void drm_mode_object_put(struct drm_mode_object *obj);
struct drm_property *drm_mode_obj_find_prop_id(struct drm_mode_object *obj, uint32_t id);
void drm_object_attach_property(struct drm_mode_object *obj, struct drm_property *property,
                                uint64_t initial_value);
int drm_object_property_set_value(struct drm_mode_object *obj, struct drm_property *property,
                                  uint64_t value);
int drm_object_property_get_value(struct drm_mode_object *obj, struct drm_property *property,
                                  uint64_t *value);

#endif
