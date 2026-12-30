/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/klist.h>
#include <linux/completion.h>
#include <linux/export.h>
#include <linux/compiler.h>

/* Membership and each iterator own one reference. Deletion marks the node
 * so new iterators skip it, leaving both directions usable by current ones. */
#define KNODE_DEAD ((uintptr_t)1)
struct klist_waiter {
    struct list_head link;
    struct klist_node *node;
    struct completion done;
};
static LIST_HEAD(waiters);
static DEFINE_SPINLOCK(waiters_lock);

static struct klist *owner(struct klist_node *n)
{
    return (struct klist *)((uintptr_t)READ_ONCE(n->n_klist) & ~KNODE_DEAD);
}

static bool deleted(struct klist_node *n)
{
    return (uintptr_t)n->n_klist & KNODE_DEAD;
}

void klist_init(struct klist *list, void (*get)(struct klist_node *), void (*put)(struct klist_node *))
{
    spin_lock_init(&list->k_lock);
    INIT_LIST_HEAD(&list->k_list);
    list->get = get;
    list->put = put;
}
EXPORT_SYMBOL_GPL(klist_init);

static void add_node(struct klist_node *n, struct klist *list, struct list_head *pos, bool before)
{
    unsigned long flags;
    kref_init(&n->n_ref);
    WRITE_ONCE(n->n_klist, list);
    if (list->get) list->get(n);
    spin_lock_irqsave(&list->k_lock, flags);
    if (before) list_add_tail(&n->n_node, pos);
    else list_add(&n->n_node, pos);
    spin_unlock_irqrestore(&list->k_lock, flags);
}

void klist_add_head(struct klist_node *n, struct klist *list)
{
    add_node(n, list, &list->k_list, false);
}
EXPORT_SYMBOL_GPL(klist_add_head);

void klist_add_tail(struct klist_node *n, struct klist *list)
{
    add_node(n, list, &list->k_list, true);
}
EXPORT_SYMBOL_GPL(klist_add_tail);

void klist_add_before(struct klist_node *n, struct klist_node *pos)
{
    add_node(n, owner(pos), &pos->n_node, true);
}
EXPORT_SYMBOL_GPL(klist_add_before);

void klist_add_behind(struct klist_node *n, struct klist_node *pos)
{
    add_node(n, owner(pos), &pos->n_node, false);
}
EXPORT_SYMBOL_GPL(klist_add_behind);

static void unlink_node(struct kref *ref)
{
    struct klist_node *n = container_of(ref, struct klist_node, n_ref);
    list_del_init(&n->n_node);
    WRITE_ONCE(n->n_klist, NULL);
    spin_lock(&waiters_lock);
    struct klist_waiter *w, *next;
    list_for_each_entry_safe(w, next, &waiters, link) {
        if (w->node != n) continue;
        list_del(&w->link);
        complete(&w->done);
    }
    spin_unlock(&waiters_lock);
}

static void del_node(struct klist_node *n, struct klist_waiter *wait)
{
    struct klist *list = owner(n);
    if (!list) return;
    unsigned long flags;
    bool last = false;
    spin_lock_irqsave(&list->k_lock, flags);
    if (owner(n) != list) {
        spin_unlock_irqrestore(&list->k_lock, flags);
        return;
    }
    if (!deleted(n)) {
        WRITE_ONCE(n->n_klist, (void *)((uintptr_t)list | KNODE_DEAD));
        last = kref_put(&n->n_ref, unlink_node);
    }
    if (!last && wait) {
        wait->node = n;
        init_completion(&wait->done);
        spin_lock(&waiters_lock);
        list_add_tail(&wait->link, &waiters);
        spin_unlock(&waiters_lock);
    }
    spin_unlock_irqrestore(&list->k_lock, flags);
    if (last && list->put) list->put(n);
    if (!last && wait) wait_for_completion(&wait->done);
}

void klist_del(struct klist_node *n)
{
    del_node(n, NULL);
}
EXPORT_SYMBOL_GPL(klist_del);

/** @brief Delete and wait until the storage can be reused. */
void klist_remove(struct klist_node *n)
{
    struct klist_waiter wait;
    del_node(n, &wait);
}
EXPORT_SYMBOL_GPL(klist_remove);

int klist_node_attached(struct klist_node *n)
{
    return READ_ONCE(n->n_klist) != NULL;
}
EXPORT_SYMBOL_GPL(klist_node_attached);

void klist_iter_init_node(struct klist *list, struct klist_iter *iter, struct klist_node *n)
{
    iter->i_klist = list;
    iter->i_cur = NULL;
    if (!n) return;
    unsigned long flags;
    spin_lock_irqsave(&list->k_lock, flags);
    if (owner(n) == list && kref_get_unless_zero(&n->n_ref)) iter->i_cur = n;
    spin_unlock_irqrestore(&list->k_lock, flags);
}
EXPORT_SYMBOL_GPL(klist_iter_init_node);

void klist_iter_init(struct klist *list, struct klist_iter *iter)
{
    klist_iter_init_node(list, iter, NULL);
}
EXPORT_SYMBOL_GPL(klist_iter_init);

static struct klist_node *step(struct klist_iter *iter, bool reverse, bool finish)
{
    struct klist *list = iter->i_klist;
    struct klist_node *old = iter->i_cur, *found = NULL;
    unsigned long flags;
    spin_lock_irqsave(&list->k_lock, flags);
    struct list_head *pos = old ? &old->n_node : &list->k_list;
    if (!finish) {
        for (;;) {
            pos = reverse ? pos->prev : pos->next;
            if (pos == &list->k_list) break;
            struct klist_node *n = list_entry(pos, struct klist_node, n_node);
            if (deleted(n)) continue;
            kref_get(&n->n_ref);
            found = n;
            break;
        }
    }
    iter->i_cur = found;
    bool last = old && kref_put(&old->n_ref, unlink_node);
    spin_unlock_irqrestore(&list->k_lock, flags);
    if (last && list->put) list->put(old);
    return found;
}

struct klist_node *klist_next(struct klist_iter *iter)
{
    return step(iter, false, false);
}
EXPORT_SYMBOL_GPL(klist_next);

struct klist_node *klist_prev(struct klist_iter *iter)
{
    return step(iter, true, false);
}
EXPORT_SYMBOL_GPL(klist_prev);

void klist_iter_exit(struct klist_iter *iter)
{
    if (iter->i_cur) step(iter, false, true);
}
EXPORT_SYMBOL_GPL(klist_iter_exit);
