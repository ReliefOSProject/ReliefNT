/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_LIST_H
#define RELIEFNT_LINUX_LIST_H
#include <linux/container_of.h>
#include <linux/types.h>

/* Circular intrusive lists. The caller serializes mutations and owns nodes. */
#define LIST_HEAD_INIT(name) { &(name), &(name) }
#define LIST_HEAD(name) struct list_head name = LIST_HEAD_INIT(name)
static inline void INIT_LIST_HEAD(struct list_head *head)
{
    head->next = head->prev = head;
}
static inline bool list_empty(const struct list_head *head)
{
    return head->next == head;
}
static inline void __list_splice(const struct list_head *list,
                                 struct list_head *prev, struct list_head *next)
{
    list->next->prev = prev;
    list->prev->next = next;
    prev->next = list->next;
    next->prev = list->prev;
}
static inline void list_splice(const struct list_head *list, struct list_head *head)
{ if (!list_empty(list)) __list_splice(list, head, head->next); }
static inline void list_splice_tail(const struct list_head *list, struct list_head *head)
{ if (!list_empty(list)) __list_splice(list, head->prev, head); }
static inline void list_splice_init(struct list_head *list, struct list_head *head)
{ list_splice(list, head); INIT_LIST_HEAD(list); }
static inline void list_splice_tail_init(struct list_head *list, struct list_head *head)
{ list_splice_tail(list, head); INIT_LIST_HEAD(list); }

static inline void list_add_tail(struct list_head *node, struct list_head *head)
{
    node->next = head;
    node->prev = head->prev;
    node->prev->next = node;
    head->prev = node;
}
static inline void list_add(struct list_head *node, struct list_head *head)
{
    list_add_tail(node, head->next);
}
static inline void list_del(struct list_head *node)
{
    node->prev->next = node->next;
    node->next->prev = node->prev;
    node->next = node->prev = NULL;
}
static inline void list_del_init(struct list_head *node)
{
    list_del(node);
    INIT_LIST_HEAD(node);
}
static inline void list_move_tail(struct list_head *node, struct list_head *head)
{
    list_del(node);
    list_add_tail(node, head);
}
static inline void list_move(struct list_head *node, struct list_head *head)
{
    list_del(node);
    list_add(node, head);
}
#define list_entry(ptr, type, member) container_of(ptr, type, member)
#define list_first_entry(head, type, member) list_entry((head)->next, type, member)
#define list_last_entry(head, type, member) list_entry((head)->prev, type, member)
#define list_first_entry_or_null(head, type, member) \
    (list_empty(head) ? NULL : list_first_entry(head, type, member))
#define list_next_entry(pos, member) list_entry((pos)->member.next, __typeof__(*(pos)), member)
#define list_prev_entry(pos, member) list_entry((pos)->member.prev, __typeof__(*(pos)), member)
#define list_for_each(pos, head) \
    for ((pos) = (head)->next; (pos) != (head); (pos) = (pos)->next)
#define list_for_each_safe(pos, n, head) \
    for ((pos) = (head)->next, (n) = (pos)->next; (pos) != (head); (pos) = (n), (n) = (pos)->next)
#define list_for_each_entry(pos, head, member) \
    for ((pos) = list_first_entry(head, __typeof__(*(pos)), member); \
         &(pos)->member != (head); (pos) = list_next_entry(pos, member))
#define list_for_each_entry_reverse(pos, head, member) \
    for ((pos) = list_entry((head)->prev, __typeof__(*(pos)), member); \
         &(pos)->member != (head); (pos) = list_prev_entry(pos, member))
#define list_for_each_entry_safe(pos, n, head, member) \
    for ((pos) = list_first_entry(head, __typeof__(*(pos)), member), (n) = list_next_entry(pos, member); \
         &(pos)->member != (head); (pos) = (n), (n) = list_next_entry(n, member))

#define HLIST_HEAD_INIT { .first = NULL }
#define HLIST_HEAD(name) struct hlist_head name = HLIST_HEAD_INIT
static inline void INIT_HLIST_HEAD(struct hlist_head *h) { h->first = NULL; }
static inline void INIT_HLIST_NODE(struct hlist_node *n) { n->next = NULL; n->pprev = NULL; }
static inline int hlist_unhashed(const struct hlist_node *n) { return !n->pprev; }
static inline int hlist_unhashed_lockless(const struct hlist_node *n)
{
    return !__atomic_load_n(&n->pprev, __ATOMIC_RELAXED);
}
static inline int hlist_empty(const struct hlist_head *h) { return !h->first; }

static inline void __hlist_del(struct hlist_node *n)
{
    *n->pprev = n->next;
    if (n->next) n->next->pprev = n->pprev;
}

static inline void hlist_del(struct hlist_node *n)
{
    __hlist_del(n);
    n->next = (void *)0x100;
    n->pprev = (void *)0x122;
}

static inline void hlist_del_init(struct hlist_node *n)
{
    if (!hlist_unhashed(n)) {
        __hlist_del(n);
        INIT_HLIST_NODE(n);
    }
}

static inline void hlist_add_head(struct hlist_node *n, struct hlist_head *h)
{
    n->next = h->first;
    n->pprev = &h->first;
    if (h->first) h->first->pprev = &n->next;
    h->first = n;
}
static inline void hlist_add_before(struct hlist_node *n, struct hlist_node *next)
{
    n->next = next;
    n->pprev = next->pprev;
    next->pprev = &n->next;
    *n->pprev = n;
}
static inline void hlist_add_behind(struct hlist_node *n, struct hlist_node *prev)
{
    n->next = prev->next;
    n->pprev = &prev->next;
    if (n->next) n->next->pprev = &n->next;
    prev->next = n;
}

#define hlist_entry(ptr, type, member) container_of(ptr, type, member)
#define hlist_entry_safe(ptr, type, member) ({ \
    __typeof__(ptr) __p = (ptr); __p ? hlist_entry(__p, type, member) : NULL; })
#define hlist_for_each(pos, head) \
    for ((pos) = (head)->first; (pos); (pos) = (pos)->next)
#define hlist_for_each_safe(pos, n, head) \
    for ((pos) = (head)->first; (pos) && ((n) = (pos)->next, 1); (pos) = (n))
#define hlist_for_each_entry(pos, head, member) \
    for ((pos) = hlist_entry_safe((head)->first, __typeof__(*(pos)), member); \
         (pos); (pos) = hlist_entry_safe((pos)->member.next, __typeof__(*(pos)), member))
#define hlist_for_each_entry_safe(pos, n, head, member) \
    for ((pos) = hlist_entry_safe((head)->first, __typeof__(*(pos)), member); \
         (pos) && ((n) = (pos)->member.next, 1); \
         (pos) = hlist_entry_safe(n, __typeof__(*(pos)), member))
#endif
