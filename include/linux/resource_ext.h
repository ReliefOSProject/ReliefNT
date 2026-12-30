/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RESOURCE_EXT_H
#define _LINUX_RESOURCE_EXT_H
#include <linux/ioport.h>
#include <linux/list.h>
#include <linux/slab.h>

struct resource_win {
    struct resource res;
    resource_size_t offset;
};
struct resource_entry {
    struct list_head node;
    struct resource *res;
    resource_size_t offset;
    struct resource __res;
};

struct resource_entry *resource_list_create_entry(struct resource *res, size_t extra_size);
void resource_list_free(struct list_head *head);
static inline void resource_list_add(struct resource_entry *e, struct list_head *list)
{
    list_add(&e->node, list);
}
static inline void resource_list_add_tail(struct resource_entry *e, struct list_head *list)
{
    list_add_tail(&e->node, list);
}
static inline void resource_list_del(struct resource_entry *e) { list_del(&e->node); }
static inline void resource_list_free_entry(struct resource_entry *e) { kfree(e); }
static inline void resource_list_destroy_entry(struct resource_entry *e)
{
    resource_list_del(e);
    resource_list_free_entry(e);
}
#define resource_list_for_each_entry(e, head) list_for_each_entry(e, head, node)
#define resource_list_for_each_entry_safe(e, next, head) list_for_each_entry_safe(e, next, head, node)
static inline struct resource_entry *resource_list_first_type(struct list_head *list, unsigned long type)
{
    struct resource_entry *e;
    resource_list_for_each_entry(e, list)
        if (resource_type(e->res) == type) return e;
    return NULL;
}
#endif
