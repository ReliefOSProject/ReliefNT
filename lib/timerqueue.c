/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/timerqueue.h>

/* Queue owners hold their clock lock. Equal expiration times preserve
 * insertion order, including when an expired callback re-arms itself. */
bool timerqueue_add(struct timerqueue_head *head, struct timerqueue_node *node)
{
    struct rb_node **link = &head->rb_root.rb_root.rb_node, *parent = NULL;
    bool first = true;
    while (*link) {
        parent = *link;
        struct timerqueue_node *entry = rb_entry(parent, struct timerqueue_node, node);
        if (node->expires < entry->expires)
            link = &parent->rb_left;
        else {
            first = false;
            link = &parent->rb_right;
        }
    }
    rb_link_node(&node->node, parent, link);
    rb_insert_color_cached(&node->node, &head->rb_root, first);
    return first;
}
EXPORT_SYMBOL_GPL(timerqueue_add);

bool timerqueue_del(struct timerqueue_head *head, struct timerqueue_node *node)
{
    rb_erase_cached(&node->node, &head->rb_root);
    RB_CLEAR_NODE(&node->node);
    return !RB_EMPTY_ROOT(&head->rb_root.rb_root);
}
EXPORT_SYMBOL_GPL(timerqueue_del);

struct timerqueue_node *timerqueue_iterate_next(struct timerqueue_node *node)
{
    if (!node) return NULL;
    return rb_entry_safe(rb_next(&node->node), struct timerqueue_node, node);
}
EXPORT_SYMBOL_GPL(timerqueue_iterate_next);
