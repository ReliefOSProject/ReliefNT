/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/export.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "base.h"

struct swnode {
    struct kobject kobj;
    struct fwnode_handle fwnode;
    const struct software_node *node;
    struct swnode *parent;
    struct list_head entry;
    int id;
    bool allocated, managed;
};

static struct kset *swnode_kset;
static DEFINE_IDA(swnode_ida);
static LIST_HEAD(swnodes);
static DEFINE_MUTEX(swnode_lock);
static const struct fwnode_operations software_node_ops;

static int __init software_node_init(void)
{
    if (!kernel_kobj) return -ENODEV;
    swnode_kset = kset_create_and_add("software_nodes", NULL, kernel_kobj);
    return swnode_kset ? 0 : -ENOMEM;
}
postcore_initcall(software_node_init);

static const void *property_data(const struct property_entry *prop)
{
    return prop->is_inline ? (const void *)&prop->value : prop->pointer;
}

void property_entries_free(const struct property_entry *properties)
{
    if (IS_ERR_OR_NULL(properties)) return;
    for (const struct property_entry *p = properties; p->name; p++) {
        const void *values = property_data(p);
        if (values && p->type == DEV_PROP_STRING) {
            const char *const *strings = values;
            for (size_t i = 0; i < p->length / sizeof(*strings); ++i)
                kfree(strings[i]);
        }
        if (!p->is_inline) kfree(p->pointer);
        kfree(p->name);
    }
    kfree(properties);
}
EXPORT_SYMBOL_GPL(property_entries_free);

/** @brief Own a terminated property array, including every referenced string.
 *
 * References identify registered provider nodes by identity. Their argument
 * arrays are copied, while the provider definitions remain caller-owned.
 */
struct property_entry *property_entries_dup(const struct property_entry *properties)
{
    if (!properties) return NULL;
    size_t count = 0;
    while (properties[count].name) ++count;
    struct property_entry *copy = kcalloc(count + 1, sizeof(*copy), GFP_KERNEL);
    if (!copy) return ERR_PTR(-ENOMEM);
    int ret = -ENOMEM;
    for (size_t i = 0; i < count; ++i) {
        const struct property_entry *src = &properties[i];
        struct property_entry *dst = &copy[i];
        const void *values = property_data(src);
        if ((src->is_inline && src->length > sizeof(src->value)) ||
            (!values && src->length) || src->type > DEV_PROP_REF ||
            (src->type == DEV_PROP_STRING && src->length % sizeof(char *)) ||
            (src->type == DEV_PROP_REF && src->length % sizeof(struct software_node_ref_args))) {
            ret = -EINVAL;
            goto fail;
        }
        dst->name = kstrdup(src->name, GFP_KERNEL);
        if (!dst->name) goto fail;
        dst->type = src->type;
        dst->length = src->length;
        dst->is_inline = src->length <= sizeof(dst->value);
        void *out = &dst->value;
        if (!dst->is_inline) {
            out = kzalloc(src->length, GFP_KERNEL);
            if (!out) goto fail;
            dst->pointer = out;
        }
        if (src->type == DEV_PROP_STRING) {
            const char *const *in = values;
            char **strings = out;
            for (size_t j = 0; j < src->length / sizeof(char *); ++j) {
                if (!in[j]) continue;
                strings[j] = kstrdup(in[j], GFP_KERNEL);
                if (!strings[j]) goto fail;
            }
        } else if (src->length) {
            memcpy(out, values, src->length);
        }
    }
    return copy;
fail:
    property_entries_free(copy);
    return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(property_entries_dup);

bool is_software_node(const struct fwnode_handle *fwnode)
{
    return !IS_ERR_OR_NULL(fwnode) && fwnode->ops == &software_node_ops;
}
EXPORT_SYMBOL_GPL(is_software_node);

static struct swnode *to_swnode(const struct fwnode_handle *fwnode)
{
    if (!is_software_node(fwnode)) return NULL;
    return container_of((struct fwnode_handle *)fwnode, struct swnode, fwnode);
}

const struct software_node *to_software_node(const struct fwnode_handle *fwnode)
{
    struct swnode *swnode = to_swnode(fwnode);
    return swnode ? swnode->node : NULL;
}
EXPORT_SYMBOL_GPL(to_software_node);

static struct swnode *find_swnode(const struct software_node *node)
{
    struct swnode *swnode;
    list_for_each_entry(swnode, &swnodes, entry)
        if (swnode->node == node) return swnode;
    return NULL;
}

struct fwnode_handle *software_node_fwnode(const struct software_node *node)
{
    mutex_lock(&swnode_lock);
    struct swnode *swnode = find_swnode(node);
    mutex_unlock(&swnode_lock);
    return swnode ? &swnode->fwnode : NULL;
}
EXPORT_SYMBOL_GPL(software_node_fwnode);

const struct software_node *software_node_find_by_name(const struct software_node *parent,
                                                        const char *name)
{
    if (!name) return NULL;
    struct swnode *swnode;
    const struct software_node *node = NULL;
    mutex_lock(&swnode_lock);
    list_for_each_entry(swnode, &swnodes, entry) {
        if (swnode->node->parent == parent && swnode->node->name &&
            !strcmp(swnode->node->name, name) && kobject_get_unless_zero(&swnode->kobj)) {
            node = swnode->node;
            break;
        }
    }
    mutex_unlock(&swnode_lock);
    return node;
}
EXPORT_SYMBOL_GPL(software_node_find_by_name);

static const struct property_entry *property_entry_get(const struct fwnode_handle *node, const char *name)
{
    const struct software_node *sw = to_software_node(node);
    if (!sw || !sw->properties || !name) return NULL;
    for (const struct property_entry *prop = sw->properties; prop->name; ++prop)
        if (!strcmp(name, prop->name)) return prop;
    return NULL;
}

static bool software_node_property_present(const struct fwnode_handle *node, const char *name)
{
    return property_entry_get(node, name) != NULL;
}

static int software_node_read_int_array(const struct fwnode_handle *node, const char *name,
                                         unsigned int size, void *out, size_t count)
{
    const struct property_entry *p = property_entry_get(node, name);
    if (!p) return -EINVAL;
    if (p->type > DEV_PROP_U64 || size != (1U << p->type)) return -EPROTO;
    if (!out) return p->length / size;
    if (!p->length || !property_data(p)) return -ENODATA;
    if (count > p->length / size) return -EOVERFLOW;
    memcpy(out, property_data(p), size * count);
    return 0;
}

static int software_node_read_string_array(const struct fwnode_handle *node, const char *name,
                                            const char **out, size_t count)
{
    const struct property_entry *p = property_entry_get(node, name);
    if (!p) return -EINVAL;
    if (p->type != DEV_PROP_STRING) return -EPROTO;
    size_t n = p->length / sizeof(*out);
    if (!out) return n;
    if (!n || !property_data(p)) return -ENODATA;
    if (count < n) n = count;
    memcpy(out, property_data(p), n * sizeof(*out));
    return n;
}

static int software_node_get_reference_args(const struct fwnode_handle *node, const char *name,
                                             const char *nargs_prop, unsigned int nargs,
                                             unsigned int index, struct fwnode_reference_args *args)
{
    const struct property_entry *prop = property_entry_get(node, name);
    if (!prop) return -ENOENT;
    if (prop->type != DEV_PROP_REF) return -EINVAL;
    const struct software_node_ref_args *refs = property_data(prop);
    if (index >= prop->length / sizeof(*refs) || !refs || !refs[index].node) return -ENOENT;
    const struct software_node_ref_args *ref = &refs[index];
    mutex_lock(&swnode_lock);
    struct swnode *target = find_swnode(ref->node);
    struct fwnode_handle *provider = target ? fwnode_handle_get(&target->fwnode) : NULL;
    mutex_unlock(&swnode_lock);
    if (!provider) return -ENOENT;
    if ((nargs_prop && fwnode_property_read_u32(provider, nargs_prop, &nargs)) ||
        nargs > ref->nargs || nargs > NR_FWNODE_REFERENCE_ARGS) {
        fwnode_handle_put(provider);
        return -EINVAL;
    }
    if (args) {
        args->fwnode = provider;
        args->nargs = nargs;
        memcpy(args->args, ref->args, nargs * sizeof(*ref->args));
    } else {
        fwnode_handle_put(provider);
    }
    return 0;
}

static struct fwnode_handle *software_node_get(struct fwnode_handle *node)
{
    return kobject_get_unless_zero(&to_swnode(node)->kobj) ? node : NULL;
}

static void software_node_put(struct fwnode_handle *node)
{
    kobject_put(&to_swnode(node)->kobj);
}

static const char *software_node_get_name(const struct fwnode_handle *node)
{
    return to_swnode(node)->kobj.name;
}

static const char *software_node_get_name_prefix(const struct fwnode_handle *node)
{
    return to_swnode(node)->parent ? "/" : "";
}

static struct fwnode_handle *software_node_get_parent(const struct fwnode_handle *node)
{
    struct swnode *parent = to_swnode(node)->parent;
    return parent ? software_node_get(&parent->fwnode) : NULL;
}

static struct fwnode_handle *software_node_get_next_child(const struct fwnode_handle *node,
                                                          struct fwnode_handle *prev)
{
    struct swnode *parent = to_swnode(node), *previous = to_swnode(prev), *child;
    struct fwnode_handle *result = NULL;
    bool after = !prev;
    mutex_lock(&swnode_lock);
    list_for_each_entry(child, &swnodes, entry) {
        if (child->parent != parent) continue;
        if (!after) {
            after = previous == child;
            continue;
        }
        result = software_node_get(&child->fwnode);
        if (result) break;
    }
    mutex_unlock(&swnode_lock);
    fwnode_handle_put(prev);
    return result;
}

static struct fwnode_handle *software_node_get_named_child(const struct fwnode_handle *node,
                                                           const char *name)
{
    struct swnode *parent = to_swnode(node), *child;
    struct fwnode_handle *result = NULL;
    mutex_lock(&swnode_lock);
    list_for_each_entry(child, &swnodes, entry) {
        if (child->parent == parent && !strcmp(child->kobj.name, name)) {
            result = software_node_get(&child->fwnode);
            break;
        }
    }
    mutex_unlock(&swnode_lock);
    return result;
}

static const struct fwnode_operations software_node_ops = {
    .get = software_node_get, .put = software_node_put,
    .get_name = software_node_get_name, .get_name_prefix = software_node_get_name_prefix,
    .get_parent = software_node_get_parent, .get_next_child_node = software_node_get_next_child,
    .get_named_child_node = software_node_get_named_child,
    .property_present = software_node_property_present,
    .property_read_int_array = software_node_read_int_array,
    .property_read_string_array = software_node_read_string_array,
    .get_reference_args = software_node_get_reference_args,
};

static void software_node_release(struct kobject *kobj)
{
    struct swnode *sw = container_of(kobj, struct swnode, kobj);
    mutex_lock(&swnode_lock);
    list_del(&sw->entry);
    mutex_unlock(&swnode_lock);
    if (sw->allocated) {
        property_entries_free(sw->node->properties);
        kfree(sw->node);
    }
    ida_free(&swnode_ida, sw->id);
    kfree(sw);
}
static const struct kobj_type software_node_type = { .release = software_node_release };

static struct fwnode_handle *swnode_register(const struct software_node *node, bool allocated,
                                              bool reuse)
{
    if (!swnode_kset || !node) return ERR_PTR(-EINVAL);
    struct swnode *sw = kzalloc(sizeof(*sw), GFP_KERNEL);
    if (!sw) return ERR_PTR(-ENOMEM);
    sw->id = ida_alloc(&swnode_ida, GFP_KERNEL);
    if (sw->id < 0) {
        int ret = sw->id;
        kfree(sw);
        return ERR_PTR(ret);
    }
    sw->node = node;
    INIT_LIST_HEAD(&sw->entry);
    fwnode_init(&sw->fwnode, &software_node_ops);
    kobject_init(&sw->kobj, &software_node_type);
    sw->kobj.kset = swnode_kset;
    struct fwnode_handle *result;
    struct kobject *parent = NULL;
    mutex_lock(&swnode_lock);
    struct swnode *old = find_swnode(node);
    if (old) {
        result = reuse ? software_node_get(&old->fwnode) : NULL;
        if (!result) result = ERR_PTR(-EEXIST);
        goto out;
    }
    if (node->parent) {
        sw->parent = find_swnode(node->parent);
        if (!sw->parent || !(parent = kobject_get_unless_zero(&sw->parent->kobj))) {
            result = ERR_PTR(-EINVAL);
            goto out;
        }
    }
    int ret = node->name ? kobject_add(&sw->kobj, parent, "%s", node->name) :
                           kobject_add(&sw->kobj, parent, "node%d", sw->id);
    if (ret) {
        result = ERR_PTR(ret);
        goto out;
    }
    sw->allocated = allocated;
    list_add_tail(&sw->entry, &swnodes);
    result = &sw->fwnode;
out:
    mutex_unlock(&swnode_lock);
    kobject_put(parent);
    if (result != &sw->fwnode) kobject_put(&sw->kobj);
    return result;
}

int software_node_register(const struct software_node *node)
{
    struct fwnode_handle *fwnode = swnode_register(node, false, false);
    return IS_ERR(fwnode) ? PTR_ERR(fwnode) : 0;
}
EXPORT_SYMBOL_GPL(software_node_register);

void software_node_unregister(const struct software_node *node)
{
    fwnode_handle_put(software_node_fwnode(node));
}
EXPORT_SYMBOL_GPL(software_node_unregister);

int software_node_register_node_group(const struct software_node **group)
{
    if (!group) return 0;
    for (size_t i = 0; group[i]; ++i) {
        int ret = software_node_register(group[i]);
        if (ret) {
            while (i) software_node_unregister(group[--i]);
            return ret;
        }
    }
    return 0;
}
EXPORT_SYMBOL_GPL(software_node_register_node_group);

void software_node_unregister_node_group(const struct software_node **group)
{
    if (!group) return;
    size_t i = 0;
    while (group[i]) ++i;
    while (i) software_node_unregister(group[--i]);
}
EXPORT_SYMBOL_GPL(software_node_unregister_node_group);

struct fwnode_handle *fwnode_create_software_node(const struct property_entry *properties,
                                                  const struct fwnode_handle *parent)
{
    if (parent && !is_software_node(parent)) return ERR_PTR(-EINVAL);
    struct software_node *node = kzalloc(sizeof(*node), GFP_KERNEL);
    if (!node) return ERR_PTR(-ENOMEM);
    node->parent = to_software_node(parent);
    node->properties = property_entries_dup(properties);
    if (IS_ERR(node->properties)) {
        int ret = PTR_ERR(node->properties);
        kfree(node);
        return ERR_PTR(ret);
    }
    struct fwnode_handle *result = swnode_register(node, true, false);
    if (IS_ERR(result)) {
        property_entries_free(node->properties);
        kfree(node);
    }
    return result;
}
EXPORT_SYMBOL_GPL(fwnode_create_software_node);

void fwnode_remove_software_node(struct fwnode_handle *node)
{
    if (is_software_node(node)) fwnode_handle_put(node);
}
EXPORT_SYMBOL_GPL(fwnode_remove_software_node);

static struct swnode *dev_to_swnode(struct device *dev)
{
    struct fwnode_handle *primary = dev_fwnode(dev);
    if (!primary) return NULL;
    return is_software_node(primary) ? to_swnode(primary) : to_swnode(primary->secondary);
}

void software_node_notify(struct device *dev)
{
    struct swnode *sw = dev_to_swnode(dev);
    if (!sw || !dev->p || dev->p->swnode) return;
    if (sysfs_create_link(&dev->kobj, &sw->kobj, "software_node")) return;
    if (sysfs_create_link(&sw->kobj, &dev->kobj, dev_name(dev))) {
        sysfs_remove_link(&dev->kobj, "software_node");
        return;
    }
    dev->p->swnode = fwnode_handle_get(&sw->fwnode);
}

void software_node_notify_remove(struct device *dev)
{
    if (!dev->p || !dev->p->swnode) {
        struct swnode *managed = dev_to_swnode(dev);
        if (managed && managed->managed && managed->fwnode.dev == dev) {
            set_secondary_fwnode(dev, NULL);
            managed->fwnode.dev = NULL;
            fwnode_handle_put(&managed->fwnode);
        }
        return;
    }
    struct swnode *sw = to_swnode(dev->p->swnode);
    dev->p->swnode = NULL;
    sysfs_remove_link(&sw->kobj, dev_name(dev));
    sysfs_remove_link(&dev->kobj, "software_node");
    if (sw->managed && sw->fwnode.dev == dev) {
        set_secondary_fwnode(dev, NULL);
        sw->fwnode.dev = NULL;
        fwnode_handle_put(&sw->fwnode);
    }
    fwnode_handle_put(&sw->fwnode);
}

int device_add_software_node(struct device *dev, const struct software_node *node)
{
    if (dev_to_swnode(dev)) return -EBUSY;
    struct fwnode_handle *fwnode = swnode_register(node, false, true);
    if (IS_ERR(fwnode)) return PTR_ERR(fwnode);
    set_secondary_fwnode(dev, fwnode);
    if (device_is_registered(dev)) software_node_notify(dev);
    return 0;
}
EXPORT_SYMBOL_GPL(device_add_software_node);

void device_remove_software_node(struct device *dev)
{
    struct swnode *sw = dev_to_swnode(dev);
    if (!sw) return;
    if (sw->managed) {
        sw->managed = false;
        sw->fwnode.dev = NULL;
    }
    software_node_notify_remove(dev);
    set_secondary_fwnode(dev, NULL);
    fwnode_handle_put(&sw->fwnode);
}
EXPORT_SYMBOL_GPL(device_remove_software_node);

int device_create_managed_software_node(struct device *dev, const struct property_entry *properties,
                                        const struct software_node *parent)
{
    if (dev_to_swnode(dev)) return -EBUSY;
    struct fwnode_handle *p = parent ? software_node_fwnode(parent) : NULL;
    if (parent && !p) return -EINVAL;
    struct fwnode_handle *node = fwnode_create_software_node(properties, p);
    if (IS_ERR(node)) return PTR_ERR(node);
    to_swnode(node)->managed = true;
    node->dev = dev;
    set_secondary_fwnode(dev, node);
    if (device_is_registered(dev)) software_node_notify(dev);
    return 0;
}
EXPORT_SYMBOL_GPL(device_create_managed_software_node);
