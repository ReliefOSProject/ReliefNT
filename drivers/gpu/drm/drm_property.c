/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/current.h>
#include <linux/export.h>
#include "drm_internal.h"
#include <linux/slab.h>
#include <reliefnt/usercopy.h>

/* Properties live until mode_config cleanup. Store the enum nodes after
 * values so adding an entry cannot fail half-way through publication. */
static int create_property(struct drm_device *dev, uint32_t flags,
                           const char *name, int count, struct drm_property **out)
{
    if (!dev || !dev->mode_config.property_list.next || !name ||
        __builtin_strlen(name) >= DRM_PROP_NAME_LEN || count < 0)
        return -EINVAL;
    uint32_t type = flags & (DRM_MODE_PROP_LEGACY_TYPE | DRM_MODE_PROP_EXTENDED_TYPE);
    size_t stride = sizeof(uint64_t);
    switch (type) {
    case DRM_MODE_PROP_ENUM:
    case DRM_MODE_PROP_BITMASK:
        stride += sizeof(struct drm_property_enum);
        break;
    case DRM_MODE_PROP_SIGNED_RANGE:
    case DRM_MODE_PROP_RANGE:
    case DRM_MODE_PROP_BLOB:
    case DRM_MODE_PROP_OBJECT:
        break;
    default:
        return -EINVAL;
    }
    if ((size_t)count > (SIZE_MAX - sizeof(struct drm_property)) / stride) return -ENOMEM;
    struct drm_property *p = kzalloc(sizeof(*p) + count * stride, GFP_KERNEL);
    if (!p) return -ENOMEM;
    p->dev = dev;
    p->flags = flags;
    p->num_values = count;
    p->values = count ? (void *)(p + 1) : NULL;
    INIT_LIST_HEAD(&p->enum_list);
    __builtin_memcpy(p->name, name, __builtin_strlen(name));
    int ret = drm_mode_object_add(dev, &p->base, DRM_MODE_OBJECT_PROPERTY);
    if (ret) {
        kfree(p);
        return ret;
    }
    list_add_tail(&p->head, &dev->mode_config.property_list);
    *out = p;
    return 0;
}

struct drm_property *drm_property_create(struct drm_device *dev, uint32_t flags,
                                          const char *name, int num_values)
{
    struct drm_property *p;
    return create_property(dev, flags, name, num_values, &p) ? NULL : p;
}
EXPORT_SYMBOL(drm_property_create);

void drm_property_destroy(struct drm_device *dev, struct drm_property *p)
{
    if (!p || p->dev != dev) return;
    list_del(&p->head);
    drm_mode_object_unregister(dev, &p->base);
    kfree(p);
}
EXPORT_SYMBOL(drm_property_destroy);

int drm_property_add_enum(struct drm_property *p, uint64_t value, const char *name)
{
    if (!p || !name || __builtin_strlen(name) >= DRM_PROP_NAME_LEN ||
        p->num_enums >= p->num_values ||
        (!drm_property_type_is(p, DRM_MODE_PROP_ENUM) &&
         (!drm_property_type_is(p, DRM_MODE_PROP_BITMASK) || value >= 64)))
        return -EINVAL;
    for (unsigned i = 0; i < p->num_enums; ++i)
        if (p->values[i] == value) return -EINVAL;
    struct drm_property_enum *entries = (void *)(p->values + p->num_values);
    struct drm_property_enum *entry = &entries[p->num_enums];
    __builtin_memcpy(entry->name, name, __builtin_strlen(name));
    entry->value = value;
    p->values[p->num_enums++] = value;
    list_add_tail(&entry->head, &p->enum_list);
    return 0;
}
EXPORT_SYMBOL(drm_property_add_enum);

static int populate_enums(struct drm_property *p, const struct drm_prop_enum_list *props,
                          unsigned int count, uint64_t bits)
{
    if (count && !props) return -EINVAL;
    bool mask = drm_property_type_is(p, DRM_MODE_PROP_BITMASK);
    for (unsigned i = 0; i < count; ++i) {
        if (mask) {
            if ((unsigned)props[i].type >= 64) return -EINVAL;
            if (!(bits & (1ULL << props[i].type))) continue;
        }
        int ret = drm_property_add_enum(p, props[i].type, props[i].name);
        if (ret) return ret;
    }
    return p->num_enums == p->num_values ? 0 : -EINVAL;
}

static struct drm_property *create_enums(struct drm_device *dev, uint32_t flags,
                                          const char *name, const struct drm_prop_enum_list *props,
                                          int count, uint64_t bits)
{
    if (count < 0) return NULL;
    int n = count;
    if (flags & DRM_MODE_PROP_BITMASK) {
        n = 0;
        for (uint64_t v = bits; v; v &= v - 1) ++n;
    }
    struct drm_property *p = drm_property_create(dev, flags, name, n);
    if (p && populate_enums(p, props, count, bits)) {
        drm_property_destroy(dev, p);
        return NULL;
    }
    return p;
}

struct drm_property *drm_property_create_enum(struct drm_device *dev, uint32_t flags,
                                               const char *name, const struct drm_prop_enum_list *props,
                                               int num_values)
{
    return create_enums(dev, flags | DRM_MODE_PROP_ENUM, name, props, num_values, 0);
}
EXPORT_SYMBOL(drm_property_create_enum);

struct drm_property *drm_property_create_bitmask(struct drm_device *dev, uint32_t flags,
                                                  const char *name, const struct drm_prop_enum_list *props,
                                                  int num_props, uint64_t supported_bits)
{
    return create_enums(dev, flags | DRM_MODE_PROP_BITMASK, name, props, num_props, supported_bits);
}
EXPORT_SYMBOL(drm_property_create_bitmask);

static struct drm_property *create_range(struct drm_device *dev, uint32_t flags,
                                          const char *name, uint64_t min, uint64_t max)
{
    struct drm_property *p = drm_property_create(dev, flags, name, 2);
    if (p) {
        p->values[0] = min;
        p->values[1] = max;
    }
    return p;
}

struct drm_property *drm_property_create_range(struct drm_device *dev, uint32_t flags,
                                                const char *name, uint64_t min, uint64_t max)
{
    return create_range(dev, flags | DRM_MODE_PROP_RANGE, name, min, max);
}
EXPORT_SYMBOL(drm_property_create_range);

struct drm_property *drm_property_create_signed_range(struct drm_device *dev, uint32_t flags,
                                                       const char *name, int64_t min, int64_t max)
{
    return create_range(dev, flags | DRM_MODE_PROP_SIGNED_RANGE, name, min, max);
}
EXPORT_SYMBOL(drm_property_create_signed_range);

struct drm_property *drm_property_create_bool(struct drm_device *dev, uint32_t flags,
                                               const char *name)
{
    return drm_property_create_range(dev, flags, name, 0, 1);
}
EXPORT_SYMBOL(drm_property_create_bool);

struct drm_property *drm_property_create_object(struct drm_device *dev, uint32_t flags,
                                                 const char *name, uint32_t type)
{
    struct drm_property *p = drm_property_create(dev, flags | DRM_MODE_PROP_OBJECT, name, 1);
    if (p) p->values[0] = type;
    return p;
}
EXPORT_SYMBOL(drm_property_create_object);

struct drm_property *drm_mode_obj_find_prop_id(struct drm_mode_object *obj, uint32_t id)
{
    struct drm_object_properties *props = obj->properties;
    if (props)
        for (unsigned int i = 0; i < props->count; ++i)
            if (props->properties[i]->base.id == id)
                return props->properties[i];
    return NULL;
}

bool drm_property_change_valid_get(struct drm_property *p, uint64_t value,
                                   struct drm_mode_object **ref)
{
    *ref = NULL;
    if (p->flags & DRM_MODE_PROP_IMMUTABLE)
        return false;
    uint32_t type = p->flags & (DRM_MODE_PROP_LEGACY_TYPE | DRM_MODE_PROP_EXTENDED_TYPE);
    switch (type) {
    case DRM_MODE_PROP_RANGE:
        return p->num_values == 2 && value >= p->values[0] && value <= p->values[1];
    case DRM_MODE_PROP_SIGNED_RANGE:
        return p->num_values == 2 && (int64_t)value >= (int64_t)p->values[0] &&
               (int64_t)value <= (int64_t)p->values[1];
    case DRM_MODE_PROP_BITMASK: {
        uint64_t valid = 0;
        for (unsigned int i = 0; i < p->num_enums; ++i) {
            if (p->values[i] >= 64)
                return false;
            valid |= 1ULL << p->values[i];
        }
        return !(value & ~valid);
    }
    case DRM_MODE_PROP_OBJECT:
    case DRM_MODE_PROP_BLOB:
        if (!value)
            return true;
        if (value > UINT32_MAX || (type == DRM_MODE_PROP_OBJECT && p->num_values != 1))
            return false;
        *ref = drm_mode_object_find(p->dev, NULL, value,
            type == DRM_MODE_PROP_BLOB ? DRM_MODE_OBJECT_BLOB : (uint32_t)p->values[0]);
        return *ref != NULL;
    case DRM_MODE_PROP_ENUM:
        for (unsigned int i = 0; i < p->num_enums; ++i)
            if (p->values[i] == value)
                return true;
    }
    return false;
}

void drm_property_change_valid_put(struct drm_property *property, struct drm_mode_object *ref)
{
    (void)property;
    drm_mode_object_put(ref);
}

static uint64_t *property_value(struct drm_mode_object *obj, const struct drm_property *p)
{
    struct drm_object_properties *props = obj->properties;
    if (props)
        for (unsigned int i = 0; i < props->count; ++i)
            if (props->properties[i] == p)
                return &props->values[i];
    return NULL;
}

void drm_object_attach_property(struct drm_mode_object *obj, struct drm_property *p, uint64_t value)
{
    struct drm_object_properties *props = obj->properties;
    if (!p || !props || props->count >= DRM_OBJECT_MAX_PROPERTY ||
        property_value(obj, p))
        return;
    props->properties[props->count] = p;
    props->values[props->count++] = value;
}
EXPORT_SYMBOL(drm_object_attach_property);

int drm_object_property_set_value(struct drm_mode_object *obj, struct drm_property *p, uint64_t value)
{
    uint64_t *slot = property_value(obj, p);
    if (!slot)
        return -EINVAL;
    *slot = value;
    return 0;
}
EXPORT_SYMBOL(drm_object_property_set_value);

int drm_object_property_get_default_value(struct drm_mode_object *obj, struct drm_property *p, uint64_t *value)
{
    const uint64_t *slot = property_value(obj, p);
    if (!slot || !value)
        return -EINVAL;
    *value = *slot;
    return 0;
}
EXPORT_SYMBOL(drm_object_property_get_default_value);

int drm_object_property_get_value(struct drm_mode_object *obj, struct drm_property *p, u64 *value)
{
    if (!p || !value) return -EINVAL;
    if (drm_drv_uses_atomic_modeset(p->dev) && !(p->flags & DRM_MODE_PROP_IMMUTABLE))
        return drm_atomic_get_property(obj, p, value);
    return drm_object_property_get_default_value(obj, p, value);
}
EXPORT_SYMBOL(drm_object_property_get_value);

int drm_mode_getproperty_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_get_property *arg = data;
    struct drm_property *p = drm_property_find(dev, file, arg->prop_id);
    if (!p)
        return -ENOENT;
    __builtin_memcpy(arg->name, p->name, sizeof(arg->name));
    arg->flags = p->flags;
    int ret = drm_kms_copy_prefix(current, arg->values_ptr, arg->count_values, p->values,
                                  p->num_values, sizeof(*p->values));
    if (ret)
        return ret;
    arg->count_values = p->num_values;
    if (p->flags & (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK)) {
        struct drm_property_enum *entry;
        unsigned i = 0;
        list_for_each_entry(entry, &p->enum_list, head) {
            if (i >= arg->count_enum_blobs) break;
            struct drm_mode_property_enum wire = {.value = entry->value};
            __builtin_memcpy(wire.name, entry->name, sizeof(wire.name));
            uint64_t offset = (uint64_t)i++ * sizeof(wire);
            if (arg->enum_blob_ptr > UINT64_MAX - offset) return -EFAULT;
            ret = drm_kms_copy_array(current, arg->enum_blob_ptr + offset, 1, &wire, 1, sizeof(wire));
            if (ret) return ret;
        }
        arg->count_enum_blobs = p->num_enums;
    } else if (p->flags & DRM_MODE_PROP_BLOB) {
        arg->count_enum_blobs = 0;
    }
    return ret;
}

static int copy_properties(struct task_struct *task, struct drm_file *file, struct drm_mode_object *obj,
                           uint64_t ids, uint64_t values, uint32_t *count)
{
    const struct drm_object_properties *props = obj->properties;
    if (!props)
        return -EINVAL;
    uint32_t n = 0;
    for (unsigned int i = 0; i < props->count; ++i) {
        struct drm_property *p = props->properties[i];
        if ((p->flags & DRM_MODE_PROP_ATOMIC) && !file->atomic)
            continue;
        if (n < *count) {
            uint64_t id_offset = n * sizeof(uint32_t), val_offset = n * sizeof(uint64_t);
            if (ids > UINT64_MAX - id_offset || values > UINT64_MAX - val_offset)
                return -EFAULT;
            u64 value;
            int ret = drm_object_property_get_value(obj, p, &value);
            if (ret) return ret;
            ret = drm_kms_copy_array(task, ids + id_offset, 1, &p->base.id, 1, sizeof(uint32_t));
            if (!ret)
                ret = drm_kms_copy_array(task, values + val_offset, 1, &value, 1, sizeof(value));
            if (ret)
                return ret;
        }
        ++n;
    }
    *count = n;
    return 0;
}

int drm_kms_get_properties(struct task_struct *task, struct drm_file *file, struct drm_mode_object *obj,
                           u64 ids, u64 values, u32 *count)
{
    struct drm_modeset_lock *lock;
    switch (obj->type) {
    case DRM_MODE_OBJECT_CONNECTOR:
        lock = &file->minor->dev->mode_config.connection_mutex;
        break;
    case DRM_MODE_OBJECT_CRTC:
        lock = &obj_to_crtc(obj)->mutex;
        break;
    case DRM_MODE_OBJECT_PLANE:
        lock = &obj_to_plane(obj)->mutex;
        break;
    default:
        return -EINVAL;
    }
    int ret = drm_modeset_lock_single_interruptible(lock);
    if (ret) return ret;
    ret = copy_properties(task, file, obj, ids, values, count);
    drm_modeset_unlock(lock);
    return ret;
}

static void blob_free(struct kref *ref)
{
    struct drm_property_blob *blob = container_of(ref, struct drm_property_blob, base.refcount);
    struct drm_mode_config *config = &blob->dev->mode_config;
    mutex_lock(&config->blob_lock);
    list_del(&blob->head);
    mutex_unlock(&config->blob_lock);
    drm_mode_object_unregister(blob->dev, &blob->base);
    kfree(blob);
}

struct drm_property_blob *drm_property_create_blob(struct drm_device *dev, size_t length,
                                                   const void *data)
{
    if (!length || length > INT32_MAX - sizeof(struct drm_property_blob))
        return ERR_PTR(-EINVAL);
    struct drm_property_blob *blob = kzalloc(sizeof(*blob) + length, GFP_KERNEL);
    if (!blob)
        return ERR_PTR(-ENOMEM);
    *blob = (struct drm_property_blob){.dev = dev, .length = length, .data = blob + 1};
    if (data)
        __builtin_memcpy(blob->data, data, length);
    INIT_LIST_HEAD(&blob->head_file);
    int ret = __drm_mode_object_add(dev, &blob->base, DRM_MODE_OBJECT_BLOB, true, blob_free);
    if (ret) {
        kfree(blob);
        return ERR_PTR(ret);
    }
    mutex_lock(&dev->mode_config.blob_lock);
    list_add_tail(&blob->head, &dev->mode_config.property_blob_list);
    mutex_unlock(&dev->mode_config.blob_lock);
    return blob;
}
EXPORT_SYMBOL(drm_property_create_blob);

struct drm_property_blob *drm_property_lookup_blob(struct drm_device *dev, uint32_t id)
{
    struct drm_mode_object *obj = drm_mode_object_find(dev, NULL, id, DRM_MODE_OBJECT_BLOB);
    return obj ? obj_to_blob(obj) : NULL;
}
EXPORT_SYMBOL(drm_property_lookup_blob);

struct drm_property_blob *drm_property_blob_get(struct drm_property_blob *blob)
{
    if (blob)
        drm_mode_object_get(&blob->base);
    return blob;
}
EXPORT_SYMBOL(drm_property_blob_get);

void drm_property_blob_put(struct drm_property_blob *blob)
{
    if (blob)
        drm_mode_object_put(&blob->base);
}
EXPORT_SYMBOL(drm_property_blob_put);

bool drm_property_replace_blob(struct drm_property_blob **blob, struct drm_property_blob *new_blob)
{
    struct drm_property_blob *old = *blob;
    if (old == new_blob) return false;
    *blob = drm_property_blob_get(new_blob);
    drm_property_blob_put(old);
    return true;
}
EXPORT_SYMBOL(drm_property_replace_blob);

int drm_property_replace_blob_from_id(struct drm_device *dev, struct drm_property_blob **blob,
                                      uint64_t id, ssize_t size, ssize_t elem_size, bool *replaced)
{
    if (id > UINT32_MAX) return -EINVAL;
    struct drm_property_blob *next = id ? drm_property_lookup_blob(dev, id) : NULL;
    if (id && (!next || (size > 0 && next->length != (size_t)size) ||
               (elem_size > 0 && next->length % (size_t)elem_size))) {
        drm_property_blob_put(next);
        return -EINVAL;
    }
    *replaced |= drm_property_replace_blob(blob, next);
    drm_property_blob_put(next);
    return 0;
}
EXPORT_SYMBOL(drm_property_replace_blob_from_id);

int drm_property_replace_global_blob(struct drm_device *dev, struct drm_property_blob **replace,
                                     size_t length, const void *data, struct drm_mode_object *obj,
                                     struct drm_property *prop)
{
    struct drm_property_blob *next = length && data ? drm_property_create_blob(dev, length, data) : NULL;
    if (IS_ERR(next)) return PTR_ERR(next);
    if (obj) {
        int ret = drm_object_property_set_value(obj, prop, next ? next->base.id : 0);
        if (ret) {
            drm_property_blob_put(next);
            return ret;
        }
    }
    drm_property_blob_put(*replace);
    *replace = next;
    return 0;
}
EXPORT_SYMBOL(drm_property_replace_global_blob);

int drm_kms_blob_destroy(struct drm_file *file, uint32_t id)
{
    struct drm_property_blob *blob = drm_property_lookup_blob(file->minor->dev, id);
    if (!blob)
        return -ENOENT;
    struct drm_mode_config *cfg = &file->minor->dev->mode_config;
    struct drm_property_blob *entry;
    bool owned = false;
    mutex_lock(&cfg->blob_lock);
    list_for_each_entry(entry, &file->blobs, head_file) {
        if (entry != blob) continue;
        list_del_init(&blob->head_file);
        owned = true;
        break;
    }
    mutex_unlock(&cfg->blob_lock);
    if (owned) drm_property_blob_put(blob);
    drm_property_blob_put(blob);
    return owned ? 0 : -EPERM;
}

void drm_property_destroy_user_blobs(struct drm_device *dev, struct drm_file *file)
{
    (void)dev;
    struct drm_property_blob *blob, *next;
    list_for_each_entry_safe(blob, next, &file->blobs, head_file) {
        list_del_init(&blob->head_file);
        drm_property_blob_put(blob);
    }
}

int drm_mode_destroyblob_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    return drm_kms_blob_destroy(file, ((struct drm_mode_destroy_blob *)data)->blob_id);
}

int drm_mode_getblob_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    (void)file;
    struct drm_mode_get_blob *arg = data;
    struct drm_property_blob *blob = drm_property_lookup_blob(dev, arg->blob_id);
    if (!blob)
        return -ENOENT;
    int ret = 0;
    if (arg->length == blob->length)
        ret = drm_kms_copy_array(current, arg->data, arg->length, blob->data, blob->length, 1);
    if (!ret)
        arg->length = blob->length;
    drm_property_blob_put(blob);
    return ret;
}

int drm_mode_createblob_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    if (!drm_core_check_feature(dev, DRIVER_MODESET)) return -EOPNOTSUPP;
    struct drm_mode_create_blob *arg = data;
    struct drm_property_blob *blob = drm_property_create_blob(dev, arg->length, NULL);
    if (IS_ERR(blob))
        return PTR_ERR(blob);
#ifdef CONFIG_SWAP
    int ret = drm_user_import(current, blob->data, arg->data, arg->length);
#else
    int ret = user_copy_from_task(current, blob->data, arg->data, arg->length) < 0 ? -EFAULT : 0;
#endif
    if (ret) {
        drm_property_blob_put(blob);
        return ret;
    }
    mutex_lock(&dev->mode_config.blob_lock);
    list_add_tail(&blob->head_file, &file->blobs);
    mutex_unlock(&dev->mode_config.blob_lock);
    arg->blob_id = blob->base.id;
    return 0;
}
