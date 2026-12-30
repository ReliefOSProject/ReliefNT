/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_NOTIFIER_H
#define _LINUX_NOTIFIER_H
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/errno.h>

struct notifier_block;
typedef int (*notifier_fn_t)(struct notifier_block *, unsigned long, void *);
struct notifier_block {
    notifier_fn_t notifier_call;
    struct notifier_block *next;
    int priority;
};
struct blocking_notifier_head {
    struct rw_semaphore rwsem;
    struct notifier_block *head;
};
struct atomic_notifier_head {
    spinlock_t lock;
    struct notifier_block *head;
};
struct raw_notifier_head {
    struct notifier_block *head;
};

#define NOTIFY_DONE 0
#define NOTIFY_OK 1
#define NOTIFY_STOP_MASK 0x8000
#define NOTIFY_STOP (NOTIFY_STOP_MASK | NOTIFY_OK)
#define NOTIFY_BAD (NOTIFY_STOP_MASK | 2)
#define BLOCKING_INIT_NOTIFIER_HEAD(h) do { init_rwsem(&(h)->rwsem); (h)->head = NULL; } while (0)
#define ATOMIC_INIT_NOTIFIER_HEAD(h) do { spin_lock_init(&(h)->lock); (h)->head = NULL; } while (0)
#define RAW_INIT_NOTIFIER_HEAD(h) do { (h)->head = NULL; } while (0)
#define BLOCKING_NOTIFIER_INIT(name) { .rwsem = __RWSEM_INITIALIZER((name).rwsem) }
#define ATOMIC_NOTIFIER_INIT(name) { .lock = __SPIN_LOCK_UNLOCKED((name).lock) }
#define RAW_NOTIFIER_INIT(name) { .head = NULL }
#define BLOCKING_NOTIFIER_HEAD(name) struct blocking_notifier_head name = BLOCKING_NOTIFIER_INIT(name)
#define ATOMIC_NOTIFIER_HEAD(name) struct atomic_notifier_head name = ATOMIC_NOTIFIER_INIT(name)
#define RAW_NOTIFIER_HEAD(name) struct raw_notifier_head name = RAW_NOTIFIER_INIT(name)
#define NOTIFIER_DECL(type) \
    int type##_notifier_chain_register(struct type##_notifier_head *, struct notifier_block *); \
    int type##_notifier_chain_unregister(struct type##_notifier_head *, struct notifier_block *); \
    int type##_notifier_call_chain(struct type##_notifier_head *, unsigned long, void *)
NOTIFIER_DECL(blocking);
NOTIFIER_DECL(atomic);
NOTIFIER_DECL(raw);
#undef NOTIFIER_DECL
int blocking_notifier_chain_register_unique_prio(struct blocking_notifier_head *nh,
                                                  struct notifier_block *nb);
int atomic_notifier_chain_register_unique_prio(struct atomic_notifier_head *nh,
                                                struct notifier_block *nb);

static inline int notifier_from_errno(int err)
{
    return err ? NOTIFY_STOP_MASK | (NOTIFY_OK - err) : NOTIFY_OK;
}
static inline int notifier_to_errno(int rc)
{
    rc &= ~NOTIFY_STOP_MASK;
    return rc > NOTIFY_OK ? NOTIFY_OK - rc : 0;
}
#endif
