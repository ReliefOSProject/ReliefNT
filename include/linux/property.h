/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PROPERTY_H_
#define _LINUX_PROPERTY_H_
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fwnode.h>
#include <linux/array_size.h>

enum dev_prop_type {
    DEV_PROP_U8, DEV_PROP_U16, DEV_PROP_U32, DEV_PROP_U64, DEV_PROP_STRING, DEV_PROP_REF,
};

struct software_node;
struct software_node_ref_args {
    const struct software_node *node;
    unsigned int nargs;
    u64 args[NR_FWNODE_REFERENCE_ARGS];
};
struct property_entry {
    const char *name;
    size_t length;
    bool is_inline;
    enum dev_prop_type type;
    union {
        const void *pointer;
        union {
            u8 u8_data[8];
            u16 u16_data[4];
            u32 u32_data[2];
            u64 u64_data[1];
            const char *str[sizeof(u64) / sizeof(char *)];
        } value;
    };
};
struct software_node {
    const char *name;
    const struct software_node *parent;
    const struct property_entry *properties;
};

#define SOFTWARE_NODE_REFERENCE(ref, ...) ((const struct software_node_ref_args){ \
    .node = (ref), .nargs = sizeof((u64[]){ 0, ##__VA_ARGS__ }) / sizeof(u64) - 1, \
    .args = { __VA_ARGS__ } })
#define SOFTWARE_NODE(n, props, p) ((struct software_node){ .name = (n), .parent = (p), \
    .properties = (props) })

#define __PROPERTY_SCALAR(n, t, field, size, val) ((struct property_entry){ \
    .name = (n), .length = (size), .type = DEV_PROP_##t, .is_inline = true, .value.field = { val } })
#define __PROPERTY_ARRAY(n, t, p, count, size) ((struct property_entry){ \
    .name = (n), .type = DEV_PROP_##t, .pointer = (p), .length = (count) * (size) })
#define PROPERTY_ENTRY_BOOL(n) ((struct property_entry){ .name = (n), .is_inline = true })
#define PROPERTY_ENTRY_U8(n, v) __PROPERTY_SCALAR(n, U8, u8_data, sizeof(u8), v)
#define PROPERTY_ENTRY_U16(n, v) __PROPERTY_SCALAR(n, U16, u16_data, sizeof(u16), v)
#define PROPERTY_ENTRY_U32(n, v) __PROPERTY_SCALAR(n, U32, u32_data, sizeof(u32), v)
#define PROPERTY_ENTRY_U64(n, v) __PROPERTY_SCALAR(n, U64, u64_data, sizeof(u64), v)
#define PROPERTY_ENTRY_STRING(n, v) __PROPERTY_SCALAR(n, STRING, str, sizeof(char *), v)
#define PROPERTY_ENTRY_U8_ARRAY_LEN(n, p, c) __PROPERTY_ARRAY(n, U8, p, c, sizeof(u8))
#define PROPERTY_ENTRY_U16_ARRAY_LEN(n, p, c) __PROPERTY_ARRAY(n, U16, p, c, sizeof(u16))
#define PROPERTY_ENTRY_U32_ARRAY_LEN(n, p, c) __PROPERTY_ARRAY(n, U32, p, c, sizeof(u32))
#define PROPERTY_ENTRY_U64_ARRAY_LEN(n, p, c) __PROPERTY_ARRAY(n, U64, p, c, sizeof(u64))
#define PROPERTY_ENTRY_STRING_ARRAY_LEN(n, p, c) __PROPERTY_ARRAY(n, STRING, p, c, sizeof(char *))
#define PROPERTY_ENTRY_REF_ARRAY_LEN(n, p, c) \
    __PROPERTY_ARRAY(n, REF, p, c, sizeof(struct software_node_ref_args))
#define PROPERTY_ENTRY_U8_ARRAY(n, p) PROPERTY_ENTRY_U8_ARRAY_LEN(n, p, ARRAY_SIZE(p))
#define PROPERTY_ENTRY_U16_ARRAY(n, p) PROPERTY_ENTRY_U16_ARRAY_LEN(n, p, ARRAY_SIZE(p))
#define PROPERTY_ENTRY_U32_ARRAY(n, p) PROPERTY_ENTRY_U32_ARRAY_LEN(n, p, ARRAY_SIZE(p))
#define PROPERTY_ENTRY_U64_ARRAY(n, p) PROPERTY_ENTRY_U64_ARRAY_LEN(n, p, ARRAY_SIZE(p))
#define PROPERTY_ENTRY_STRING_ARRAY(n, p) PROPERTY_ENTRY_STRING_ARRAY_LEN(n, p, ARRAY_SIZE(p))
#define PROPERTY_ENTRY_REF_ARRAY(n, p) PROPERTY_ENTRY_REF_ARRAY_LEN(n, p, ARRAY_SIZE(p))
#define PROPERTY_ENTRY_REF(n, ref, ...) \
    PROPERTY_ENTRY_REF_ARRAY_LEN(n, &SOFTWARE_NODE_REFERENCE(ref, ##__VA_ARGS__), 1)

struct property_entry *property_entries_dup(const struct property_entry *properties);
void property_entries_free(const struct property_entry *properties);
bool is_software_node(const struct fwnode_handle *fwnode);
const struct software_node *to_software_node(const struct fwnode_handle *fwnode);
struct fwnode_handle *software_node_fwnode(const struct software_node *node);
const struct software_node *software_node_find_by_name(const struct software_node *parent,
                                                        const char *name);
int software_node_register(const struct software_node *node);
void software_node_unregister(const struct software_node *node);
int software_node_register_node_group(const struct software_node **group);
void software_node_unregister_node_group(const struct software_node **group);
struct fwnode_handle *fwnode_create_software_node(const struct property_entry *properties,
                                                  const struct fwnode_handle *parent);
void fwnode_remove_software_node(struct fwnode_handle *node);
int device_add_software_node(struct device *dev, const struct software_node *node);
void device_remove_software_node(struct device *dev);
int device_create_managed_software_node(struct device *dev, const struct property_entry *properties,
                                        const struct software_node *parent);

struct fwnode_handle *__dev_fwnode(struct device *dev);
const struct fwnode_handle *__dev_fwnode_const(const struct device *dev);
#define dev_fwnode(dev) _Generic((dev), const struct device *: __dev_fwnode_const, \
                                 default: __dev_fwnode)(dev)
struct fwnode_handle *fwnode_handle_get(struct fwnode_handle *node);
void fwnode_handle_put(struct fwnode_handle *node);
const char *fwnode_get_name(const struct fwnode_handle *node);
const char *fwnode_get_name_prefix(const struct fwnode_handle *node);
struct fwnode_handle *fwnode_get_parent(const struct fwnode_handle *node);
struct fwnode_handle *fwnode_get_next_child_node(const struct fwnode_handle *node,
                                                  struct fwnode_handle *prev);
struct fwnode_handle *fwnode_get_named_child_node(const struct fwnode_handle *node, const char *name);
struct fwnode_handle *device_get_next_child_node(const struct device *dev, struct fwnode_handle *prev);
struct fwnode_handle *device_get_named_child_node(const struct device *dev, const char *name);
bool fwnode_device_is_available(const struct fwnode_handle *node);
const void *device_get_match_data(const struct device *dev);
int fwnode_property_get_reference_args(const struct fwnode_handle *node, const char *prop,
                                       const char *nargs_prop, unsigned int nargs,
                                       unsigned int index, struct fwnode_reference_args *args);
struct fwnode_handle *fwnode_find_reference(const struct fwnode_handle *node,
                                            const char *name, unsigned int index);
int fwnode_irq_get(const struct fwnode_handle *node, unsigned int index);
bool fwnode_property_present(const struct fwnode_handle *node, const char *name);
bool device_property_present(const struct device *dev, const char *name);
static inline bool fwnode_property_read_bool(const struct fwnode_handle *node, const char *name)
{
    return fwnode_property_present(node, name);
}
static inline bool device_property_read_bool(const struct device *dev, const char *name)
{
    return device_property_present(dev, name);
}

#define fwnode_for_each_child_node(node, child) \
    for ((child) = fwnode_get_next_child_node((node), NULL); (child); \
         (child) = fwnode_get_next_child_node((node), (child)))
#define device_for_each_child_node(dev, child) \
    for ((child) = device_get_next_child_node((dev), NULL); (child); \
         (child) = device_get_next_child_node((dev), (child)))

#define DECLARE_PROPERTY_READ(prefix, owner, type) \
    int prefix##_property_read_##type##_array(const struct owner *obj, const char *name, \
                                               type *out, size_t count); \
    static inline int prefix##_property_read_##type(const struct owner *obj, const char *name, type *out) \
    { return prefix##_property_read_##type##_array(obj, name, out, 1); } \
    static inline int prefix##_property_count_##type(const struct owner *obj, const char *name) \
    { return prefix##_property_read_##type##_array(obj, name, NULL, 0); }
#define DECLARE_PROPERTY_ACCESSORS(prefix, owner) \
    DECLARE_PROPERTY_READ(prefix, owner, u8) \
    DECLARE_PROPERTY_READ(prefix, owner, u16) \
    DECLARE_PROPERTY_READ(prefix, owner, u32) \
    DECLARE_PROPERTY_READ(prefix, owner, u64) \
    int prefix##_property_read_string_array(const struct owner *, const char *, const char **, size_t); \
    static inline int prefix##_property_string_array_count(const struct owner *obj, const char *name) \
    { return prefix##_property_read_string_array(obj, name, NULL, 0); } \
    int prefix##_property_read_string(const struct owner *, const char *, const char **); \
    int prefix##_property_match_string(const struct owner *, const char *, const char *)
DECLARE_PROPERTY_ACCESSORS(fwnode, fwnode_handle);
DECLARE_PROPERTY_ACCESSORS(device, device);
#undef DECLARE_PROPERTY_ACCESSORS
#undef DECLARE_PROPERTY_READ
#endif
