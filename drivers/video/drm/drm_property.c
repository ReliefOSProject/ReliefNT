/* SPDX-License-Identifier: Apache-2.0 */
#include "drm_internal.h"
#include <linux/slab.h>
#include <reliefnt/usercopy.h>

/* Properties live until mode_config cleanup. Store the enum nodes after
 * values so adding an entry cannot fail half-way through publication. */
static int create_property(struct drm_device *dev, uint32_t id, uint32_t flags,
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
    int ret = drm_mode_object_register(dev, &p->base, id, DRM_MODE_OBJECT_PROPERTY, NULL);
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
    return create_property(dev, 0, flags, name, num_values, &p) ? NULL : p;
}

void drm_property_destroy(struct drm_device *dev, struct drm_property *p)
{
    if (!p || p->dev != dev) return;
    list_del(&p->head);
    drm_mode_object_unregister(dev, &p->base);
    kfree(p);
}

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

struct drm_property *drm_property_create_bitmask(struct drm_device *dev, uint32_t flags,
                                                  const char *name, const struct drm_prop_enum_list *props,
                                                  int num_props, uint64_t supported_bits)
{
    return create_enums(dev, flags | DRM_MODE_PROP_BITMASK, name, props, num_props, supported_bits);
}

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

struct drm_property *drm_property_create_signed_range(struct drm_device *dev, uint32_t flags,
                                                       const char *name, int64_t min, int64_t max)
{
    return create_range(dev, flags | DRM_MODE_PROP_SIGNED_RANGE, name, min, max);
}

struct drm_property *drm_property_create_bool(struct drm_device *dev, uint32_t flags,
                                               const char *name)
{
    return drm_property_create_range(dev, flags, name, 0, 1);
}

struct drm_property *drm_property_create_object(struct drm_device *dev, uint32_t flags,
                                                 const char *name, uint32_t type)
{
    struct drm_property *p = drm_property_create(dev, flags | DRM_MODE_PROP_OBJECT, name, 1);
    if (p) p->values[0] = type;
    return p;
}

/* Fixed-ID compatibility for previously published display objects. */
int drm_kms_property_create(struct drm_device *dev, const struct drm_kms_property *spec,
                            struct drm_property **out)
{
    if (!spec || spec->count > INT32_MAX) return -EINVAL;
    struct drm_property *p;
    int ret = create_property(dev, spec->id, spec->flags, spec->name, spec->count, &p);
    if (ret) return ret;
    if (spec->flags & (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK))
        ret = populate_enums(p, spec->enums, spec->count, UINT64_MAX);
    else if (spec->count > 2)
        ret = -EINVAL;
    else if (spec->count)
        __builtin_memcpy(p->values, spec->values, spec->count * sizeof(*p->values));
    if (ret) {
        drm_property_destroy(dev, p);
        return ret;
    }
    if (out) *out = p;
    return 0;
}

int drm_kms_property_add(struct drm_device *dev, const struct drm_kms_property *spec)
{
    return drm_kms_property_create(dev, spec, NULL);
}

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
    if (!p || obj->dev != p->dev || !props || props->count >= DRM_OBJECT_MAX_PROPERTY ||
        property_value(obj, p))
        return;
    props->properties[props->count] = p;
    props->values[props->count++] = value;
}

int drm_object_property_set_value(struct drm_mode_object *obj, struct drm_property *p, uint64_t value)
{
    uint64_t *slot = property_value(obj, p);
    if (!slot)
        return -EINVAL;
    *slot = value;
    return 0;
}

int drm_object_property_get_value(struct drm_mode_object *obj, struct drm_property *p, uint64_t *value)
{
    const uint64_t *slot = property_value(obj, p);
    if (!slot || !value)
        return -EINVAL;
    *value = *slot;
    return 0;
}

int drm_kms_attach(struct drm_mode_object *obj, uint32_t id, uint64_t value)
{
    struct drm_property *p = drm_property_find(obj->dev, NULL, id);
    if (!p || !obj->properties || property_value(obj, p))
        return -EINVAL;
    if (obj->properties->count == DRM_OBJECT_MAX_PROPERTY)
        return -ENOSPC;
    drm_object_attach_property(obj, p, value);
    return 0;
}

void drm_kms_set(struct drm_mode_object *obj, uint32_t id, uint64_t value)
{
    struct drm_property *p = drm_property_find(obj->dev, NULL, id);
    if (p)
        (void)drm_object_property_set_value(obj, p, value);
}

int drm_kms_get_property(struct task *task, struct drm_file *file, struct drm_mode_get_property *arg)
{
    struct drm_property *p = drm_property_find(file->device, file, arg->prop_id);
    if (!p)
        return -ENOENT;
    __builtin_memcpy(arg->name, p->name, sizeof(arg->name));
    arg->flags = p->flags;
    int ret = drm_kms_copy_prefix(task, arg->values_ptr, arg->count_values, p->values,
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
            ret = drm_kms_copy_array(task, arg->enum_blob_ptr + offset, 1, &wire, 1, sizeof(wire));
            if (ret) return ret;
        }
        arg->count_enum_blobs = p->num_enums;
    } else if (p->flags & DRM_MODE_PROP_BLOB) {
        arg->count_enum_blobs = 0;
    }
    return ret;
}

int drm_kms_get_properties(struct task *task, struct drm_file *file, struct drm_mode_object *obj,
                           uint64_t ids, uint64_t values, uint32_t *count)
{
    const struct drm_object_properties *props = obj->properties;
    if (!props)
        return -EINVAL;
    uint32_t n = 0;
    for (unsigned int i = 0; i < props->count; ++i) {
        const struct drm_property *p = props->properties[i];
        if ((p->flags & DRM_MODE_PROP_ATOMIC) && !file->atomic)
            continue;
        if (n < *count) {
            uint64_t id_offset = n * sizeof(uint32_t), val_offset = n * sizeof(uint64_t);
            if (ids > UINT64_MAX - id_offset || values > UINT64_MAX - val_offset)
                return -EFAULT;
            int ret = drm_kms_copy_array(task, ids + id_offset, 1, &p->base.id, 1, sizeof(uint32_t));
            if (!ret)
                ret = drm_kms_copy_array(task, values + val_offset, 1, &props->values[i], 1, sizeof(uint64_t));
            if (ret)
                return ret;
        }
        ++n;
    }
    *count = n;
    return 0;
}

/* Preserve the existing bounded allocation policy. Kernel-owned EDIDs and
 * legacy modes must still fit when userspace has filled its quota. */
#define DRM_MAX_BLOBS 256u
#define DRM_MAX_BLOB_BYTES (64u * 1024u)

static void blob_free(struct drm_mode_object *obj)
{
    --obj->dev->mode_config.num_blob;
    kfree(obj);
}

struct drm_property_blob *drm_property_create_blob(struct drm_device *dev, size_t length,
                                                   const void *data)
{
    if (!length || length > DRM_MAX_BLOB_BYTES)
        return ERR_PTR(-EINVAL);
    if (dev->mode_config.num_blob >= DRM_MAX_BLOBS)
        return ERR_PTR(-ENOSPC);
    struct drm_property_blob *blob = kzalloc(sizeof(*blob) + length, GFP_KERNEL);
    if (!blob)
        return ERR_PTR(-ENOMEM);
    *blob = (struct drm_property_blob){.dev = dev, .length = length, .data = blob + 1};
    if (data)
        __builtin_memcpy(blob->data, data, length);
    else
        __builtin_memset(blob->data, 0, length);
    int ret = drm_mode_object_register(dev, &blob->base, 0, DRM_MODE_OBJECT_BLOB, blob_free);
    if (ret) {
        kfree(blob);
        return ERR_PTR(ret);
    }
    ++dev->mode_config.num_blob;
    return blob;
}

struct drm_property_blob *drm_property_lookup_blob(struct drm_device *dev, uint32_t id)
{
    return (struct drm_property_blob *)drm_mode_object_find(dev, NULL, id, DRM_MODE_OBJECT_BLOB);
}

struct drm_property_blob *drm_property_blob_get(struct drm_property_blob *blob)
{
    if (blob)
        drm_mode_object_get(&blob->base);
    return blob;
}

void drm_property_blob_put(struct drm_property_blob *blob)
{
    if (blob)
        drm_mode_object_put(&blob->base);
}

bool drm_property_replace_blob(struct drm_property_blob **blob, struct drm_property_blob *new_blob)
{
    struct drm_property_blob *old = *blob;
    if (old == new_blob) return false;
    *blob = drm_property_blob_get(new_blob);
    drm_property_blob_put(old);
    return true;
}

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

int drm_kms_update_edid(struct drm_kms_output *out, const void *data, size_t size, uint32_t property)
{
    struct drm_property_blob *old = out->connector.edid_blob_ptr;
    if (size && !data) return -EINVAL;
    if ((!size && !old) || (old && old->length == size && !__builtin_memcmp(old->data, data, size)))
        return 0;
    struct drm_connector *conn = &out->connector;
    return drm_property_replace_global_blob(conn->dev, &conn->edid_blob_ptr, size, data,
                                             &conn->base, drm_property_find(conn->dev, NULL, property));
}

int drm_kms_blob_destroy(struct drm_file *file, uint32_t id)
{
    struct drm_property_blob *blob = drm_property_lookup_blob(file->device, id);
    if (!blob)
        return -ENOENT;
    struct drm_property_blob **link = &file->blobs;
    while (*link && *link != blob)
        link = &(*link)->next;
    if (!*link) {
        drm_property_blob_put(blob);
        return -EPERM;
    }
    *link = blob->next;
    blob->next = NULL;
    blob->owner = NULL;
    drm_property_blob_put(blob);
    drm_property_blob_put(blob);
    return 0;
}

void drm_kms_blobs_release(struct drm_file *file)
{
    while (file->blobs) {
        struct drm_property_blob *blob = file->blobs;
        file->blobs = blob->next;
        blob->next = NULL;
        blob->owner = NULL;
        drm_property_blob_put(blob);
    }
}

int drm_kms_blob_ioctl(struct task *task, struct drm_file *file, uint32_t command, void *data)
{
    struct drm_device *dev = file->device;
    if (command == DRM_IOCTL_MODE_DESTROYPROPBLOB)
        return drm_kms_blob_destroy(file, ((struct drm_mode_destroy_blob *)data)->blob_id);
    if (command == DRM_IOCTL_MODE_GETPROPBLOB) {
        struct drm_mode_get_blob *arg = data;
        struct drm_property_blob *blob = drm_property_lookup_blob(dev, arg->blob_id);
        if (!blob)
            return -ENOENT;
        int ret = 0;
        if (arg->length == blob->length)
            ret = drm_kms_copy_array(task, arg->data, arg->length, blob->data, blob->length, 1);
        if (!ret)
            arg->length = blob->length;
        drm_property_blob_put(blob);
        return ret;
    }

    struct drm_mode_create_blob *arg = data;
    if (dev->mode_config.num_blob >= DRM_MAX_BLOBS - dev->mode_config.num_crtc)
        return -ENOSPC;
    struct drm_property_blob *blob = drm_property_create_blob(dev, arg->length, NULL);
    if (IS_ERR(blob))
        return PTR_ERR(blob);
#ifdef CONFIG_SWAP
    int ret = drm_user_import(task, blob->data, arg->data, arg->length);
#else
    int ret = user_copy_from_task(task, blob->data, arg->data, arg->length) < 0 ? -EFAULT : 0;
#endif
    if (ret) {
        drm_property_blob_put(blob);
        return ret;
    }
    blob->owner = file;
    blob->next = file->blobs;
    file->blobs = blob;
    arg->blob_id = blob->base.id;
    return 0;
}
