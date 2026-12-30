/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KLIST_H
#define _LINUX_KLIST_H
#include <linux/list.h>
#include <linux/kref.h>
#include <linux/spinlock.h>

struct klist_node;
struct klist {
    spinlock_t k_lock;
    struct list_head k_list;
    void (*get)(struct klist_node *);
    void (*put)(struct klist_node *);
} __attribute__((aligned(sizeof(void *))));

struct klist_node {
    void *n_klist;
    struct list_head n_node;
    struct kref n_ref;
};
struct klist_iter {
    struct klist *i_klist;
    struct klist_node *i_cur;
};

#define KLIST_INIT(name, acquire, release) { \
    .k_lock = __SPIN_LOCK_UNLOCKED(name.k_lock), .k_list = LIST_HEAD_INIT(name.k_list), \
    .get = (acquire), .put = (release) }
#define DEFINE_KLIST(name, acquire, release) struct klist name = KLIST_INIT(name, acquire, release)

void klist_init(struct klist *list, void (*get)(struct klist_node *), void (*put)(struct klist_node *));
void klist_add_head(struct klist_node *n, struct klist *list);
void klist_add_tail(struct klist_node *n, struct klist *list);
void klist_add_before(struct klist_node *n, struct klist_node *pos);
void klist_add_behind(struct klist_node *n, struct klist_node *pos);
void klist_del(struct klist_node *n);
void klist_remove(struct klist_node *n);
int klist_node_attached(struct klist_node *n);
void klist_iter_init(struct klist *list, struct klist_iter *iter);
void klist_iter_init_node(struct klist *list, struct klist_iter *iter, struct klist_node *n);
struct klist_node *klist_next(struct klist_iter *iter);
struct klist_node *klist_prev(struct klist_iter *iter);
void klist_iter_exit(struct klist_iter *iter);
#endif
