/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/plist.h>
#include <linux/export.h>

/* The first member of each priority class participates in a circular
 * priority index. Other members only link into the ordered FIFO. */
void plist_add(struct plist_node *node, struct plist_head *head)
{
    struct list_head *before = &head->node_list;
    if (!plist_head_empty(head)) {
        struct plist_node *first = plist_first(head);
        struct plist_node *group = first;
        do {
            if (node->prio < group->prio) {
                before = &group->node_list;
                break;
            }
            if (node->prio == group->prio) {
                struct plist_node *next = list_entry(group->prio_list.next, struct plist_node, prio_list);
                if (next != first) before = &next->node_list;
                list_add_tail(&node->node_list, before);
                return;
            }
            group = list_entry(group->prio_list.next, struct plist_node, prio_list);
        } while (group != first);
        list_add_tail(&node->prio_list, &group->prio_list);
    }
    list_add_tail(&node->node_list, before);
}
EXPORT_SYMBOL(plist_add);

void plist_del(struct plist_node *node, struct plist_head *head)
{
    if (!list_empty(&node->prio_list)) {
        if (node->node_list.next != &head->node_list && plist_next(node)->prio == node->prio)
            list_add(&plist_next(node)->prio_list, &node->prio_list);
        list_del_init(&node->prio_list);
    }
    list_del_init(&node->node_list);
}
EXPORT_SYMBOL(plist_del);

void plist_requeue(struct plist_node *node, struct plist_head *head)
{
    plist_del(node, head);
    plist_add(node, head);
}
EXPORT_SYMBOL(plist_requeue);
