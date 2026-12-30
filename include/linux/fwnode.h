/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_FWNODE_H_
#define _LINUX_FWNODE_H_
#include <linux/list.h>
#include <linux/types.h>
struct device;
struct fwnode_handle;
#define NR_FWNODE_REFERENCE_ARGS 8
struct fwnode_reference_args {
    struct fwnode_handle *fwnode;
    unsigned int nargs;
    u64 args[NR_FWNODE_REFERENCE_ARGS];
};
struct fwnode_operations {
    int (*get_reference_args)(const struct fwnode_handle *, const char *, const char *,
                              unsigned int, unsigned int, struct fwnode_reference_args *);
    struct fwnode_handle *(*get)(struct fwnode_handle *);
    void (*put)(struct fwnode_handle *);
    bool (*device_is_available)(const struct fwnode_handle *);
    const void *(*device_get_match_data)(const struct fwnode_handle *, const struct device *);
    bool (*property_present)(const struct fwnode_handle *, const char *);
    int (*property_read_int_array)(const struct fwnode_handle *, const char *, unsigned int,
                                   void *, size_t);
    int (*property_read_string_array)(const struct fwnode_handle *, const char *, const char **,
                                     size_t);
    const char *(*get_name)(const struct fwnode_handle *);
    const char *(*get_name_prefix)(const struct fwnode_handle *);
    struct fwnode_handle *(*get_parent)(const struct fwnode_handle *);
    struct fwnode_handle *(*get_next_child_node)(const struct fwnode_handle *, struct fwnode_handle *);
    struct fwnode_handle *(*get_named_child_node)(const struct fwnode_handle *, const char *);
    int (*irq_get)(const struct fwnode_handle *, unsigned int);
};
struct fwnode_handle {
    struct fwnode_handle *secondary;
    const struct fwnode_operations *ops;
    struct device *dev;
    struct list_head suppliers, consumers;
    u8 flags;
};
static inline void fwnode_init(struct fwnode_handle *node, const struct fwnode_operations *ops)
{
    node->ops = ops;
    INIT_LIST_HEAD(&node->suppliers);
    INIT_LIST_HEAD(&node->consumers);
}
#define fwnode_has_op(node, op) ((node) && (node)->ops && (node)->ops->op)
#define fwnode_call_ptr_op(node, op, ...) \
    (fwnode_has_op(node, op) ? (node)->ops->op((node), ##__VA_ARGS__) : NULL)
#define fwnode_call_bool_op(node, op, ...) \
    (fwnode_has_op(node, op) && (node)->ops->op((node), ##__VA_ARGS__))
#define fwnode_call_int_op(node, op, ...) \
    (fwnode_has_op(node, op) ? (node)->ops->op((node), ##__VA_ARGS__) : -ENXIO)
#endif
