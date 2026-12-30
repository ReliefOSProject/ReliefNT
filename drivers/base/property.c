/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/property.h>
#include <linux/export.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/string.h>

struct fwnode_handle *__dev_fwnode(struct device *dev)
{
    return dev ? dev->fwnode : NULL;
}
EXPORT_SYMBOL_GPL(__dev_fwnode);
const struct fwnode_handle *__dev_fwnode_const(const struct device *dev)
{
    return dev ? dev->fwnode : NULL;
}
EXPORT_SYMBOL_GPL(__dev_fwnode_const);

void device_set_node(struct device *dev, struct fwnode_handle *node)
{
    dev->fwnode = node;
}
EXPORT_SYMBOL_GPL(device_set_node);

static bool is_primary(const struct fwnode_handle *node)
{
    return node && !IS_ERR(node->secondary);
}

void set_primary_fwnode(struct device *dev, struct fwnode_handle *node)
{
    struct fwnode_handle *old = dev->fwnode;
    if (old == node) return;
    struct fwnode_handle *secondary = is_primary(old) ? old->secondary : old;
    if (node) {
        if (secondary) node->secondary = secondary;
        dev->fwnode = node;
    } else if (is_primary(old)) {
        dev->fwnode = secondary;
        if (!dev->parent || dev->parent->fwnode != old) old->secondary = NULL;
    }
}
EXPORT_SYMBOL_GPL(set_primary_fwnode);

void set_secondary_fwnode(struct device *dev, struct fwnode_handle *node)
{
    if (node) node->secondary = ERR_PTR(-ENODEV);
    if (is_primary(dev->fwnode)) dev->fwnode->secondary = node;
    else dev->fwnode = node;
}
EXPORT_SYMBOL_GPL(set_secondary_fwnode);

struct fwnode_handle *fwnode_handle_get(struct fwnode_handle *node)
{
    if (IS_ERR_OR_NULL(node)) return NULL;
    return fwnode_has_op(node, get) ? node->ops->get(node) : node;
}
EXPORT_SYMBOL_GPL(fwnode_handle_get);

void fwnode_handle_put(struct fwnode_handle *node)
{
    if (!IS_ERR_OR_NULL(node) && fwnode_has_op(node, put)) node->ops->put(node);
}
EXPORT_SYMBOL_GPL(fwnode_handle_put);

const char *fwnode_get_name(const struct fwnode_handle *node)
{
    return fwnode_call_ptr_op(node, get_name);
}
EXPORT_SYMBOL_GPL(fwnode_get_name);

const char *fwnode_get_name_prefix(const struct fwnode_handle *node)
{
    return fwnode_call_ptr_op(node, get_name_prefix);
}
EXPORT_SYMBOL_GPL(fwnode_get_name_prefix);

struct fwnode_handle *fwnode_get_parent(const struct fwnode_handle *node)
{
    return fwnode_call_ptr_op(node, get_parent);
}
EXPORT_SYMBOL_GPL(fwnode_get_parent);

struct fwnode_handle *fwnode_get_next_child_node(const struct fwnode_handle *node,
                                                  struct fwnode_handle *prev)
{
    return fwnode_call_ptr_op(node, get_next_child_node, prev);
}
EXPORT_SYMBOL_GPL(fwnode_get_next_child_node);

struct fwnode_handle *device_get_next_child_node(const struct device *dev, struct fwnode_handle *prev)
{
    const struct fwnode_handle *node = dev_fwnode(dev);
    if (!node) return NULL;
    struct fwnode_handle *child = NULL;
    if (!prev || prev->ops == node->ops) {
        child = fwnode_get_next_child_node(node, prev);
        prev = NULL;
    }
    if (child || !is_primary(node)) return child;
    return fwnode_get_next_child_node(node->secondary, prev);
}
EXPORT_SYMBOL_GPL(device_get_next_child_node);

struct fwnode_handle *fwnode_get_named_child_node(const struct fwnode_handle *node, const char *name)
{
    return fwnode_call_ptr_op(node, get_named_child_node, name);
}
EXPORT_SYMBOL_GPL(fwnode_get_named_child_node);

struct fwnode_handle *device_get_named_child_node(const struct device *dev, const char *name)
{
    const struct fwnode_handle *node = dev_fwnode(dev);
    struct fwnode_handle *child = fwnode_get_named_child_node(node, name);
    return child || !is_primary(node) ? child : fwnode_get_named_child_node(node->secondary, name);
}
EXPORT_SYMBOL_GPL(device_get_named_child_node);

bool fwnode_device_is_available(const struct fwnode_handle *node)
{
    return !fwnode_has_op(node, device_is_available) || node->ops->device_is_available(node);
}
EXPORT_SYMBOL_GPL(fwnode_device_is_available);

const void *device_get_match_data(const struct device *dev)
{
    const struct fwnode_handle *node = dev_fwnode(dev);
    return fwnode_call_ptr_op(node, device_get_match_data, dev);
}
EXPORT_SYMBOL_GPL(device_get_match_data);

int fwnode_irq_get(const struct fwnode_handle *node, unsigned int index)
{
    int irq = fwnode_call_int_op(node, irq_get, index);
    return irq ? irq : -EINVAL;
}
EXPORT_SYMBOL_GPL(fwnode_irq_get);

bool fwnode_property_present(const struct fwnode_handle *node, const char *name)
{
    if (fwnode_call_bool_op(node, property_present, name)) return true;
    return is_primary(node) && fwnode_call_bool_op(node->secondary, property_present, name);
}
EXPORT_SYMBOL_GPL(fwnode_property_present);

bool device_property_present(const struct device *dev, const char *name)
{
    return fwnode_property_present(dev_fwnode(dev), name);
}
EXPORT_SYMBOL_GPL(device_property_present);

static int property_read_integer(const struct fwnode_handle *node, const char *name,
                                 unsigned int size, void *out, size_t count)
{
    int rc = fwnode_call_int_op(node, property_read_int_array, name, size, out, count);
    if (rc == -EINVAL && is_primary(node) && node->secondary)
        rc = fwnode_call_int_op(node->secondary, property_read_int_array, name, size, out, count);
    return rc;
}
#define PROPERTY_NUMERIC(type) \
    int fwnode_property_read_##type##_array(const struct fwnode_handle *node, const char *name, \
                                             type *out, size_t count) \
    { return property_read_integer(node, name, sizeof(type), out, count); } \
    EXPORT_SYMBOL_GPL(fwnode_property_read_##type##_array); \
    int device_property_read_##type##_array(const struct device *dev, const char *name, \
                                             type *out, size_t count) \
    { return fwnode_property_read_##type##_array(dev_fwnode(dev), name, out, count); } \
    EXPORT_SYMBOL_GPL(device_property_read_##type##_array)
PROPERTY_NUMERIC(u8);
PROPERTY_NUMERIC(u16);
PROPERTY_NUMERIC(u32);
PROPERTY_NUMERIC(u64);

int fwnode_property_read_string_array(const struct fwnode_handle *node, const char *name,
                                      const char **out, size_t count)
{
    int rc = fwnode_call_int_op(node, property_read_string_array, name, out, count);
    if (rc == -EINVAL && is_primary(node) && node->secondary)
        rc = fwnode_call_int_op(node->secondary, property_read_string_array, name, out, count);
    return rc;
}
EXPORT_SYMBOL_GPL(fwnode_property_read_string_array);

int fwnode_property_read_string(const struct fwnode_handle *node, const char *name, const char **out)
{
    int n = fwnode_property_read_string_array(node, name, out, 1);
    return n > 0 ? 0 : n;
}
EXPORT_SYMBOL_GPL(fwnode_property_read_string);

int fwnode_property_match_string(const struct fwnode_handle *node, const char *name, const char *value)
{
    int n = fwnode_property_read_string_array(node, name, NULL, 0);
    if (n < 0) return n;
    const char **strings = kmalloc_array(n, sizeof(*strings), GFP_KERNEL);
    if (!strings) return -ENOMEM;
    n = fwnode_property_read_string_array(node, name, strings, n);
    int result = n < 0 ? n : -ENODATA;
    for (int i = 0; i < n; ++i) {
        if (!strcmp(strings[i], value)) {
            result = i;
            break;
        }
    }
    kfree(strings);
    return result;
}
EXPORT_SYMBOL_GPL(fwnode_property_match_string);

int device_property_read_string_array(const struct device *dev, const char *name,
                                      const char **out, size_t count)
{
    return fwnode_property_read_string_array(dev_fwnode(dev), name, out, count);
}
EXPORT_SYMBOL_GPL(device_property_read_string_array);

int device_property_read_string(const struct device *dev, const char *name, const char **out)
{
    return fwnode_property_read_string(dev_fwnode(dev), name, out);
}
EXPORT_SYMBOL_GPL(device_property_read_string);

int device_property_match_string(const struct device *dev, const char *name, const char *value)
{
    return fwnode_property_match_string(dev_fwnode(dev), name, value);
}
EXPORT_SYMBOL_GPL(device_property_match_string);

/** @brief Return a referenced provider node and its firmware-specified arguments. */
int fwnode_property_get_reference_args(const struct fwnode_handle *node, const char *prop,
                                       const char *nargs_prop, unsigned int nargs,
                                       unsigned int index, struct fwnode_reference_args *args)
{
    if (!node || !prop || nargs > NR_FWNODE_REFERENCE_ARGS) return -EINVAL;
    for (; !IS_ERR_OR_NULL(node); node = node->secondary) {
        if (!fwnode_has_op(node, get_reference_args)) continue;
        int ret = node->ops->get_reference_args(node, prop, nargs_prop, nargs, index, args);
        if (ret != -ENOENT) return ret;
    }
    return -ENOENT;
}
EXPORT_SYMBOL_GPL(fwnode_property_get_reference_args);

struct fwnode_handle *fwnode_find_reference(const struct fwnode_handle *node,
                                            const char *name, unsigned int index)
{
    struct fwnode_reference_args args;
    int ret = fwnode_property_get_reference_args(node, name, NULL, 0, index, &args);
    return ret ? ERR_PTR(ret) : args.fwnode;
}
EXPORT_SYMBOL_GPL(fwnode_find_reference);
