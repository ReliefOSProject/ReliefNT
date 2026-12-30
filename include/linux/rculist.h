/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_RCULIST_H
#define __LINUX_RCULIST_H
#include <linux/list.h>
#include <linux/rcupdate.h>

static inline void list_add_tail_rcu(struct list_head *node, struct list_head *head)
{
    struct list_head *prev = head->prev;
    node->prev = prev;
    node->next = head;
    rcu_assign_pointer(prev->next, node);
    head->prev = node;
}

static inline void list_del_rcu(struct list_head *node)
{
    struct list_head *prev = node->prev, *next = node->next;
    next->prev = prev;
    rcu_assign_pointer(prev->next, next);
    node->prev = NULL;
    /* Old readers can still walk forward until synchronize_rcu(). */
}

#define list_for_each_entry_rcu(pos, head, member, ...) \
    for ((pos) = list_entry(rcu_dereference((head)->next), __typeof__(*(pos)), member); \
         &(pos)->member != (head); \
         (pos) = list_entry(rcu_dereference((pos)->member.next), __typeof__(*(pos)), member))
#endif
