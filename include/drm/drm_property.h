/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_PROPERTY_H
#define RELIEFNT_DRM_PROPERTY_H
#include <drm/drm_mode_object.h>
#include <linux/list.h>
#include <linux/types.h>

struct drm_prop_enum_list {
    int type;
    const char *name;
};

struct drm_property_enum {
    uint64_t value;
    struct list_head head;
    char name[DRM_PROP_NAME_LEN];
};

struct drm_property {
    struct drm_mode_object base;
    struct drm_device *dev;
    uint32_t flags;
    char name[DRM_PROP_NAME_LEN];
    unsigned int num_values;
    uint64_t *values;
    struct list_head head, enum_list;
    unsigned int num_enums;
};

struct drm_property_blob {
    struct drm_mode_object base;
    struct drm_device *dev;
    size_t length;
    void *data;
    struct drm_file *owner;
    struct drm_property_blob *next;
};

#define obj_to_property(obj) container_of(obj, struct drm_property, base)
#define obj_to_blob(obj) container_of(obj, struct drm_property_blob, base)

static inline bool drm_property_type_is(struct drm_property *p, uint32_t type)
{
    uint32_t extended = p->flags & DRM_MODE_PROP_EXTENDED_TYPE;
    return extended ? extended == type : (p->flags & type) != 0;
}

static inline struct drm_property *drm_property_find(struct drm_device *dev,
                                                       struct drm_file *file, uint32_t id)
{
    struct drm_mode_object *obj = drm_mode_object_find(dev, file, id, DRM_MODE_OBJECT_PROPERTY);
    return obj ? obj_to_property(obj) : NULL;
}

struct drm_property *drm_property_create(struct drm_device *dev, uint32_t flags,
                                          const char *name, int num_values);
struct drm_property *drm_property_create_range(struct drm_device *dev, uint32_t flags,
                                                const char *name, uint64_t min, uint64_t max);
struct drm_property *drm_property_create_signed_range(struct drm_device *dev, uint32_t flags,
                                                       const char *name, int64_t min, int64_t max);
struct drm_property *drm_property_create_bool(struct drm_device *dev, uint32_t flags,
                                               const char *name);
struct drm_property *drm_property_create_object(struct drm_device *dev, uint32_t flags,
                                                 const char *name, uint32_t type);
struct drm_property *drm_property_create_enum(struct drm_device *dev, uint32_t flags,
                                               const char *name, const struct drm_prop_enum_list *props,
                                               int num_values);
struct drm_property *drm_property_create_bitmask(struct drm_device *dev, uint32_t flags,
                                                  const char *name, const struct drm_prop_enum_list *props,
                                                  int num_props, uint64_t supported_bits);
int drm_property_add_enum(struct drm_property *property, uint64_t value, const char *name);
void drm_property_destroy(struct drm_device *dev, struct drm_property *property);
bool drm_property_change_valid_get(struct drm_property *property, uint64_t value,
                                   struct drm_mode_object **ref);
void drm_property_change_valid_put(struct drm_property *property, struct drm_mode_object *ref);
struct drm_property_blob *drm_property_create_blob(struct drm_device *dev, size_t length,
                                                   const void *data);
struct drm_property_blob *drm_property_lookup_blob(struct drm_device *dev, uint32_t id);
struct drm_property_blob *drm_property_blob_get(struct drm_property_blob *blob);
void drm_property_blob_put(struct drm_property_blob *blob);
bool drm_property_replace_blob(struct drm_property_blob **blob, struct drm_property_blob *new_blob);
int drm_property_replace_blob_from_id(struct drm_device *dev, struct drm_property_blob **blob,
                                      uint64_t id, ssize_t size, ssize_t elem_size, bool *replaced);
int drm_property_replace_global_blob(struct drm_device *dev, struct drm_property_blob **replace,
                                     size_t length, const void *data, struct drm_mode_object *obj,
                                     struct drm_property *prop);
#endif
