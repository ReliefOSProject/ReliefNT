/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RBTREE_H
#define _LINUX_RBTREE_H
#include <linux/container_of.h>
#include <linux/rbtree_types.h>

#define rb_parent(node) ((struct rb_node *)((node)->__rb_parent_color & ~3UL))
#define rb_entry(node, type, member) container_of(node, type, member)
#define rb_entry_safe(ptr, type, member) ({ \
    __typeof__(ptr) __p = (ptr); __p ? rb_entry(__p, type, member) : NULL; })
#define RB_EMPTY_ROOT(root) (!(root)->rb_node)
#define RB_EMPTY_NODE(node) ((node)->__rb_parent_color == (unsigned long)(node))
#define RB_CLEAR_NODE(node) ((node)->__rb_parent_color = (unsigned long)(node))
#define rb_first_cached(root) ((root)->rb_leftmost)

/** @brief Install the caller's leaf before balancing. Writers serialize tree updates. */
static inline void rb_link_node(struct rb_node *node, struct rb_node *parent, struct rb_node **link)
{
    node->__rb_parent_color = (unsigned long)parent;
    node->rb_right = node->rb_left = NULL;
    *link = node;
}

void rb_insert_color(struct rb_node *node, struct rb_root *root);
void rb_erase(struct rb_node *node, struct rb_root *root);
void rb_replace_node(struct rb_node *victim, struct rb_node *replacement, struct rb_root *root);
struct rb_node *rb_first(const struct rb_root *root);
struct rb_node *rb_last(const struct rb_root *root);
struct rb_node *rb_next(const struct rb_node *node);
struct rb_node *rb_prev(const struct rb_node *node);
struct rb_node *rb_first_postorder(const struct rb_root *root);
struct rb_node *rb_next_postorder(const struct rb_node *node);

static inline void rb_insert_color_cached(struct rb_node *node, struct rb_root_cached *tree,
                                          bool leftmost)
{
    if (leftmost) tree->rb_leftmost = node;
    rb_insert_color(node, &tree->rb_root);
}
static inline struct rb_node *rb_erase_cached(struct rb_node *node, struct rb_root_cached *tree)
{
    struct rb_node *first = NULL;
    if (tree->rb_leftmost == node) tree->rb_leftmost = first = rb_next(node);
    rb_erase(node, &tree->rb_root);
    return first;
}
static inline void rb_replace_node_cached(struct rb_node *old, struct rb_node *node,
                                          struct rb_root_cached *tree)
{
    if (tree->rb_leftmost == old) tree->rb_leftmost = node;
    rb_replace_node(old, node, &tree->rb_root);
}
#define rbtree_postorder_for_each_entry_safe(pos, next, root, member) \
    for ((pos) = rb_entry_safe(rb_first_postorder(root), __typeof__(*(pos)), member); \
         (pos) && ((next) = rb_entry_safe(rb_next_postorder(&(pos)->member), \
                                          __typeof__(*(pos)), member), true); \
         (pos) = (next))
#endif
