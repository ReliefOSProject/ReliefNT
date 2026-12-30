/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/notifier.h>
#include <linux/rcupdate.h>
#include <linux/export.h>

static int notifier_register(struct notifier_block **link, struct notifier_block *nb, bool unique)
{
    if (!nb || !nb->notifier_call) return -EINVAL;
    while (*link) {
        if (*link == nb) return -EEXIST;
        if (unique && (*link)->priority == nb->priority) return -EBUSY;
        if ((*link)->priority < nb->priority) break;
        link = &(*link)->next;
    }
    nb->next = *link;
    rcu_assign_pointer(*link, nb);
    return 0;
}

static int notifier_unregister(struct notifier_block **link, struct notifier_block *nb)
{
    while (*link) {
        if (*link == nb) {
            rcu_assign_pointer(*link, nb->next);
            return 0;
        }
        link = &(*link)->next;
    }
    return -ENOENT;
}

static int notify_chain(struct notifier_block *nb, unsigned long event, void *data)
{
    int rc = NOTIFY_DONE;
    while (nb) {
        struct notifier_block *next = rcu_dereference_raw(nb->next);
        rc = nb->notifier_call(nb, event, data);
        if (rc & NOTIFY_STOP_MASK) break;
        nb = next;
    }
    return rc;
}

int blocking_notifier_chain_register(struct blocking_notifier_head *nh, struct notifier_block *nb)
{
    down_write(&nh->rwsem);
    int rc = notifier_register(&nh->head, nb, false);
    up_write(&nh->rwsem);
    return rc;
}
EXPORT_SYMBOL_GPL(blocking_notifier_chain_register);

int blocking_notifier_chain_register_unique_prio(struct blocking_notifier_head *nh,
                                                  struct notifier_block *nb)
{
    down_write(&nh->rwsem);
    int rc = notifier_register(&nh->head, nb, true);
    up_write(&nh->rwsem);
    return rc;
}
EXPORT_SYMBOL_GPL(blocking_notifier_chain_register_unique_prio);

int blocking_notifier_chain_unregister(struct blocking_notifier_head *nh, struct notifier_block *nb)
{
    down_write(&nh->rwsem);
    int rc = notifier_unregister(&nh->head, nb);
    up_write(&nh->rwsem);
    return rc;
}
EXPORT_SYMBOL_GPL(blocking_notifier_chain_unregister);

int blocking_notifier_call_chain(struct blocking_notifier_head *nh, unsigned long event, void *data)
{
    down_read(&nh->rwsem);
    int rc = notify_chain(nh->head, event, data);
    up_read(&nh->rwsem);
    return rc;
}
EXPORT_SYMBOL_GPL(blocking_notifier_call_chain);

int atomic_notifier_chain_register(struct atomic_notifier_head *nh, struct notifier_block *nb)
{
    unsigned long flags;
    spin_lock_irqsave(&nh->lock, flags);
    int rc = notifier_register(&nh->head, nb, false);
    spin_unlock_irqrestore(&nh->lock, flags);
    return rc;
}
EXPORT_SYMBOL_GPL(atomic_notifier_chain_register);

int atomic_notifier_chain_register_unique_prio(struct atomic_notifier_head *nh,
                                                struct notifier_block *nb)
{
    unsigned long flags;
    spin_lock_irqsave(&nh->lock, flags);
    int rc = notifier_register(&nh->head, nb, true);
    spin_unlock_irqrestore(&nh->lock, flags);
    return rc;
}
EXPORT_SYMBOL_GPL(atomic_notifier_chain_register_unique_prio);

int atomic_notifier_chain_unregister(struct atomic_notifier_head *nh, struct notifier_block *nb)
{
    unsigned long flags;
    spin_lock_irqsave(&nh->lock, flags);
    int rc = notifier_unregister(&nh->head, nb);
    spin_unlock_irqrestore(&nh->lock, flags);
    synchronize_rcu();
    return rc;
}
EXPORT_SYMBOL_GPL(atomic_notifier_chain_unregister);

int atomic_notifier_call_chain(struct atomic_notifier_head *nh, unsigned long event, void *data)
{
    rcu_read_lock();
    int rc = notify_chain(rcu_dereference(nh->head), event, data);
    rcu_read_unlock();
    return rc;
}
EXPORT_SYMBOL_GPL(atomic_notifier_call_chain);

int raw_notifier_chain_register(struct raw_notifier_head *nh, struct notifier_block *nb)
{
    return notifier_register(&nh->head, nb, false);
}
EXPORT_SYMBOL_GPL(raw_notifier_chain_register);
int raw_notifier_chain_unregister(struct raw_notifier_head *nh, struct notifier_block *nb)
{
    return notifier_unregister(&nh->head, nb);
}
EXPORT_SYMBOL_GPL(raw_notifier_chain_unregister);
int raw_notifier_call_chain(struct raw_notifier_head *nh, unsigned long event, void *data)
{
    return notify_chain(nh->head, event, data);
}
EXPORT_SYMBOL_GPL(raw_notifier_call_chain);
