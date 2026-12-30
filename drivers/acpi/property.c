/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <acpi/uacpi.h>
#include <uacpi/utilities.h>
#include "internal.h"

/* Device properties UUIDs in AML byte order. */
static const u8 property_guids[][16] = {
    { 0x14, 0xd8, 0xff, 0xda, 0xba, 0x6e, 0x8c, 0x4d, 0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01 },
    { 0xc0, 0xe2, 0x11, 0x62, 0xa3, 0x58, 0xf3, 0x4a, 0x90, 0xe1, 0x92, 0x7a, 0x4e, 0x0c, 0x55, 0xa4 },
    { 0xcc, 0x06, 0xcc, 0xef, 0xac, 0x73, 0xc3, 0x4b, 0xbf, 0xf0, 0x76, 0x14, 0x38, 0x07, 0xc3, 0x89 },
    { 0x2f, 0x00, 0x4d, 0xc4, 0xf9, 0x69, 0x7d, 0x4e, 0xa9, 0x04, 0xa7, 0xba, 0xab, 0xdf, 0x43, 0xf7 },
    { 0x03, 0x11, 0x50, 0x6c, 0x89, 0xc1, 0x96, 0x42, 0xba, 0x72, 0x9b, 0xf5, 0xa2, 0x6e, 0xbe, 0x5d },
    { 0x0f, 0x03, 0x25, 0x50, 0x2f, 0x84, 0xb4, 0x4a, 0xa5, 0x61, 0x99, 0xa5, 0x18, 0x97, 0x62, 0xd0 },
};

struct acpi_device_properties {
    struct list_head list;
    uacpi_object_array package;
};

static bool property_uuid(uacpi_object *obj)
{
    uacpi_data_view view;
    if (uacpi_object_get_buffer(obj, &view) || view.length != 16) return false;
    for (size_t i = 0; i < sizeof(property_guids) / 16; ++i)
        if (!memcmp(property_guids[i], view.const_bytes, 16)) return true;
    return false;
}

void acpi_init_properties(struct acpi_device *adev)
{
    uacpi_object *dsd;
    if (uacpi_eval_simple_typed(adev->handle, "_DSD", UACPI_OBJECT_PACKAGE_BIT, &dsd)) return;
    uacpi_object_array pairs;
    if (uacpi_object_get_package(dsd, &pairs) || (pairs.count & 1)) {
        uacpi_object_unref(dsd);
        return;
    }
    /* Retain the top-level object for the lifetime of all borrowed strings. */
    adev->data.pointer = dsd;
    for (size_t i = 0; i < pairs.count; i += 2) {
        if (!property_uuid(pairs.objects[i])) continue;
        uacpi_object_array package;
        if (uacpi_object_get_package(pairs.objects[i + 1], &package)) continue;
        struct acpi_device_properties *props = kmalloc(sizeof(*props), GFP_KERNEL);
        if (!props) break;
        props->package = package;
        list_add_tail(&props->list, &adev->data.properties);
    }
}

void acpi_free_properties(struct acpi_device *adev)
{
    struct acpi_device_properties *props, *next;
    list_for_each_entry_safe(props, next, &adev->data.properties, list) {
        list_del(&props->list);
        kfree(props);
    }
    if (adev->data.pointer) uacpi_object_unref((uacpi_object *)adev->data.pointer);
}

bool is_acpi_device_node(const struct fwnode_handle *node)
{
    return node && node->ops == &acpi_device_fwnode_ops;
}
EXPORT_SYMBOL_GPL(is_acpi_device_node);

struct acpi_device *to_acpi_device_node(const struct fwnode_handle *node)
{
    return is_acpi_device_node(node) ? container_of(node, struct acpi_device, fwnode) : NULL;
}
EXPORT_SYMBOL_GPL(to_acpi_device_node);

static uacpi_object *acpi_property(const struct fwnode_handle *node, const char *name)
{
    struct acpi_device *adev = to_acpi_device_node(node);
    if (!adev || !name) return NULL;
    struct acpi_device_properties *props;
    list_for_each_entry(props, &adev->data.properties, list) {
        for (size_t i = 0; i < props->package.count; ++i) {
            uacpi_object_array pair;
            uacpi_data_view key;
            if (uacpi_object_get_package(props->package.objects[i], &pair) || pair.count != 2 ||
                uacpi_object_get_string(pair.objects[0], &key)) continue;
            if (!strcmp(key.const_text, name)) return pair.objects[1];
        }
    }
    return NULL;
}

static bool acpi_property_present(const struct fwnode_handle *node, const char *name)
{
    return acpi_property(node, name) != NULL;
}

static int acpi_property_read_int_array(const struct fwnode_handle *node, const char *name,
                                        unsigned int size, void *out, size_t count)
{
    uacpi_object *obj = acpi_property(node, name);
    if (!obj) return -EINVAL;
    if (size != 1 && size != 2 && size != 4 && size != 8) return -ENXIO;
    if (uacpi_object_get_type(obj) == UACPI_OBJECT_BUFFER) {
        uacpi_data_view bytes;
        if (size != 1 || uacpi_object_get_buffer(obj, &bytes)) return -EPROTO;
        if (!out) return bytes.length;
        if (count > bytes.length) return -EOVERFLOW;
        memcpy(out, bytes.const_bytes, count);
        return 0;
    }
    uacpi_object_array array;
    if (uacpi_object_get_type(obj) == UACPI_OBJECT_PACKAGE) {
        if (uacpi_object_get_package(obj, &array)) return -EPROTO;
    } else {
        if (uacpi_object_get_type(obj) != UACPI_OBJECT_INTEGER) return -EPROTO;
        array.objects = &obj;
        array.count = 1;
    }
    if (!out) return array.count;
    if (count > array.count) return -EOVERFLOW;
    for (size_t i = 0; i < count; ++i) {
        uacpi_u64 value;
        if (uacpi_object_get_integer(array.objects[i], &value)) return -EPROTO;
        if (size < 8 && value >> (size * 8)) return -EOVERFLOW;
        switch (size) {
        case 1: ((u8 *)out)[i] = value; break;
        case 2: ((u16 *)out)[i] = value; break;
        case 4: ((u32 *)out)[i] = value; break;
        case 8: ((u64 *)out)[i] = value; break;
        }
    }
    return 0;
}

static int acpi_property_read_string_array(const struct fwnode_handle *node, const char *name,
                                           const char **out, size_t count)
{
    uacpi_object *obj = acpi_property(node, name);
    if (!obj) return -EINVAL;
    uacpi_object_array array;
    if (uacpi_object_get_type(obj) == UACPI_OBJECT_PACKAGE) {
        if (uacpi_object_get_package(obj, &array)) return -EPROTO;
    } else {
        if (uacpi_object_get_type(obj) != UACPI_OBJECT_STRING) return -EPROTO;
        array.objects = &obj;
        array.count = 1;
    }
    if (!out) return array.count;
    if (count > array.count) count = array.count;
    for (size_t i = 0; i < count; ++i) {
        uacpi_data_view value;
        if (uacpi_object_get_string(array.objects[i], &value)) return -EPROTO;
        out[i] = value.const_text;
    }
    return count;
}

/* _DSD represents a list of references as a flat package of AML names
 * followed by integer arguments. A standalone zero reserves an empty slot. */
static int acpi_get_reference_args(const struct fwnode_handle *node, const char *name,
                                   const char *nargs_prop, unsigned int nargs,
                                   unsigned int index, struct fwnode_reference_args *args)
{
    uacpi_object *obj = acpi_property(node, name);
    if (!obj) return -ENOENT;
    struct acpi_device *adev = to_acpi_device_node(node);
    uacpi_object_array array;
    if (uacpi_object_get_package(obj, &array)) {
        array.objects = &obj;
        array.count = 1;
    }
    size_t i = 0;
    unsigned int slot = 0;
    while (i < array.count) {
        uacpi_object *ref = array.objects[i++];
        u64 value;
        if (!uacpi_object_get_integer(ref, &value)) {
            if (value) return -EINVAL;
            if (slot++ == index) return -ENOENT;
            continue;
        }
        uacpi_namespace_node *target;
        if (uacpi_object_resolve_as_aml_namepath(ref, adev->handle, &target))
            return -EINVAL;
        struct acpi_device *provider = acpi_fetch_acpi_dev(target);
        if (!provider) return -ENODEV;
        struct fwnode_handle *fwnode = acpi_fwnode_handle(provider);
        u32 count = nargs;
        if (nargs_prop && acpi_property_read_int_array(fwnode, nargs_prop, sizeof(count), &count, 1))
            return -EINVAL;
        if (count > NR_FWNODE_REFERENCE_ARGS || array.count - i < count)
            return -EINVAL;
        struct fwnode_reference_args result = { .nargs = count };
        for (unsigned int j = 0; j < count; ++j)
            if (uacpi_object_get_integer(array.objects[i++], &result.args[j])) return -EINVAL;
        if (slot++ == index) {
            if (args) {
                result.fwnode = fwnode_handle_get(fwnode);
                if (!result.fwnode) return -ENODEV;
                *args = result;
            }
            return 0;
        }
    }
    return -ENOENT;
}

static struct fwnode_handle *acpi_fwnode_get(struct fwnode_handle *node)
{
    return acpi_dev_get(to_acpi_device_node(node)) ? node : NULL;
}

static void acpi_fwnode_put(struct fwnode_handle *node)
{
    acpi_dev_put(to_acpi_device_node(node));
}

static struct fwnode_handle *acpi_fwnode_parent(const struct fwnode_handle *node)
{
    struct acpi_device *parent = acpi_dev_get(acpi_dev_parent(to_acpi_device_node(node)));
    return acpi_fwnode_handle(parent);
}

static int acpi_child_match(struct device *dev, const void *parent)
{
    return dev->parent == parent && acpi_device_is_present(to_acpi_device(dev));
}

static struct fwnode_handle *acpi_next_child(const struct fwnode_handle *node,
                                            struct fwnode_handle *prev)
{
    struct acpi_device *adev = to_acpi_device_node(node);
    struct acpi_device *old = to_acpi_device_node(prev);
    struct device *child = bus_find_device(&acpi_bus_type, old ? &old->dev : NULL, &adev->dev,
                                           acpi_child_match);
    acpi_dev_put(old);
    return child ? &to_acpi_device(child)->fwnode : NULL;
}

static struct fwnode_handle *acpi_named_child(const struct fwnode_handle *node, const char *name)
{
    struct fwnode_handle *child;
    fwnode_for_each_child_node(node, child)
        if (!strcmp(fwnode_get_name(child), name)) return child;
    return NULL;
}

static bool acpi_fwnode_available(const struct fwnode_handle *node)
{
    return acpi_device_is_present(to_acpi_device_node(node));
}

static const char *acpi_fwnode_name(const struct fwnode_handle *node)
{
    return acpi_device_bid(to_acpi_device_node(node));
}

static const char *acpi_fwnode_prefix(const struct fwnode_handle *node)
{
    struct acpi_device *adev = to_acpi_device_node(node);
    return acpi_dev_parent(adev) ? "." : "\\";
}

static const void *acpi_fwnode_match(const struct fwnode_handle *node, const struct device *dev)
{
    (void)node;
    return acpi_device_get_match_data(dev);
}

static int acpi_fwnode_irq_get(const struct fwnode_handle *node, unsigned int index)
{
    struct acpi_device *adev = to_acpi_device_node(node);
    if (!adev) return -EINVAL;
    struct resource res = { 0 };
    int ret = acpi_irq_get(adev->handle, index, &res);
    return ret ? ret : (int)res.start;
}

const struct fwnode_operations acpi_device_fwnode_ops = {
    .irq_get = acpi_fwnode_irq_get,
    .get = acpi_fwnode_get,
    .put = acpi_fwnode_put,
    .get_parent = acpi_fwnode_parent,
    .get_next_child_node = acpi_next_child,
    .get_named_child_node = acpi_named_child,
    .get_name = acpi_fwnode_name,
    .get_name_prefix = acpi_fwnode_prefix,
    .device_is_available = acpi_fwnode_available,
    .device_get_match_data = acpi_fwnode_match,
    .get_reference_args = acpi_get_reference_args,
    .property_present = acpi_property_present,
    .property_read_int_array = acpi_property_read_int_array,
    .property_read_string_array = acpi_property_read_string_array,
};
