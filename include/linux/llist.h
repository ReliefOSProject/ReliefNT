/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_LLIST_H
#define _LINUX_LLIST_H
#include <linux/container_of.h>
#include <linux/types.h>

struct llist_node { struct llist_node *next; };
struct llist_head { struct llist_node *first; };
#define LLIST_HEAD_INIT(name) { .first = NULL }
#define LLIST_HEAD(name) struct llist_head name = LLIST_HEAD_INIT(name)
#define llist_entry(ptr, type, member) container_of(ptr, type, member)
#define llist_for_each(pos, node) for ((pos) = (node); (pos); (pos) = (pos)->next)
#define llist_for_each_safe(pos, n, node) \
    for ((pos) = (node); (pos) && ((n) = (pos)->next, 1); (pos) = (n))

static inline void init_llist_head(struct llist_head *head) { head->first = NULL; }
static inline bool llist_empty(const struct llist_head *head)
{
    return !__atomic_load_n(&head->first, __ATOMIC_ACQUIRE);
}
static inline bool llist_add_batch(struct llist_node *first, struct llist_node *last,
                                   struct llist_head *head)
{
    struct llist_node *old = __atomic_load_n(&head->first, __ATOMIC_RELAXED);
    do {
        last->next = old;
    } while (!__atomic_compare_exchange_n(&head->first, &old, first, true,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    return !old;
}
static inline bool llist_add(struct llist_node *node, struct llist_head *head)
{
    return llist_add_batch(node, node, head);
}
static inline struct llist_node *llist_del_all(struct llist_head *head)
{
    return __atomic_exchange_n(&head->first, NULL, __ATOMIC_ACQUIRE);
}
#endif
