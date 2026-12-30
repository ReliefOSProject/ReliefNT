/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/async.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/export.h>

struct async_entry {
    struct list_head domain_list, global_list;
    struct work_struct work;
    async_cookie_t cookie;
    async_func_t func;
    void *data;
};

static ASYNC_DOMAIN(async_dfl_domain);
static LIST_HEAD(async_global_pending);
static DEFINE_SPINLOCK(async_lock);
static DECLARE_WAIT_QUEUE_HEAD(async_done);
static async_cookie_t next_cookie = 1;
static struct workqueue_struct *async_wq;

void async_init(void)
{
    async_wq = alloc_workqueue("async", WQ_UNBOUND, WQ_MAX_ACTIVE);
    if (!async_wq)
        async_wq = system_unbound_wq;
}

static void async_run_entry_fn(struct work_struct *work)
{
    struct async_entry *entry = container_of(work, struct async_entry, work);
    entry->func(entry->data, entry->cookie);
    unsigned long flags;
    spin_lock_irqsave(&async_lock, flags);
    list_del(&entry->domain_list);
    list_del(&entry->global_list);
    spin_unlock_irqrestore(&async_lock, flags);
    kfree(entry);
    wake_up_all(&async_done);
}

bool current_is_async(void)
{
    struct work_struct *work = current_work();
    return work && work->func == async_run_entry_fn;
}
EXPORT_SYMBOL_GPL(current_is_async);

static async_cookie_t async_enqueue(async_func_t func, void *data, int node,
                                     struct async_domain *domain, bool nocall)
{
    (void)node;
    struct async_entry *entry = kzalloc(sizeof(*entry), GFP_ATOMIC);
    unsigned long flags;
    if (!entry && nocall)
        return 0;
    spin_lock_irqsave(&async_lock, flags);
    async_cookie_t cookie = next_cookie++;
    if (entry) {
        INIT_WORK(&entry->work, async_run_entry_fn);
        entry->cookie = cookie;
        entry->func = func;
        entry->data = data;
        list_add_tail(&entry->domain_list, &domain->pending);
        if (domain->registered)
            list_add_tail(&entry->global_list, &async_global_pending);
        else
            INIT_LIST_HEAD(&entry->global_list);
    }
    spin_unlock_irqrestore(&async_lock, flags);
    if (!entry) {
        func(data, cookie);
    } else if (!queue_work(async_wq, &entry->work)) {
        if (!nocall) {
            async_run_entry_fn(&entry->work);
        } else {
            spin_lock_irqsave(&async_lock, flags);
            list_del(&entry->domain_list);
            list_del(&entry->global_list);
            spin_unlock_irqrestore(&async_lock, flags);
            kfree(entry);
            wake_up_all(&async_done);
            return 0;
        }
    }
    return cookie;
}

async_cookie_t async_schedule_node_domain(async_func_t func, void *data, int node,
                                           struct async_domain *domain)
{
    return async_enqueue(func, data, node, domain, false);
}
EXPORT_SYMBOL_GPL(async_schedule_node_domain);

async_cookie_t async_schedule_node(async_func_t func, void *data, int node)
{
    return async_schedule_node_domain(func, data, node, &async_dfl_domain);
}
EXPORT_SYMBOL_GPL(async_schedule_node);

bool async_schedule_dev_nocall(async_func_t func, struct device *dev)
{
    return async_enqueue(func, dev, dev_to_node(dev), &async_dfl_domain, true) != 0;
}
EXPORT_SYMBOL_GPL(async_schedule_dev_nocall);

static bool completed_before(async_cookie_t cookie, struct async_domain *domain)
{
    unsigned long flags;
    async_cookie_t oldest = UINT64_MAX;
    spin_lock_irqsave(&async_lock, flags);
    if (domain) {
        if (!list_empty(&domain->pending))
            oldest = list_first_entry(&domain->pending, struct async_entry, domain_list)->cookie;
    } else if (!list_empty(&async_global_pending)) {
        oldest = list_first_entry(&async_global_pending, struct async_entry, global_list)->cookie;
    }
    spin_unlock_irqrestore(&async_lock, flags);
    return oldest >= cookie;
}

void async_synchronize_cookie_domain(async_cookie_t cookie, struct async_domain *domain)
{
    wait_event(async_done, completed_before(cookie, domain));
}
EXPORT_SYMBOL_GPL(async_synchronize_cookie_domain);

void async_synchronize_cookie(async_cookie_t cookie)
{
    async_synchronize_cookie_domain(cookie, NULL);
}
EXPORT_SYMBOL_GPL(async_synchronize_cookie);

void async_synchronize_full_domain(struct async_domain *domain)
{
    async_synchronize_cookie_domain(UINT64_MAX, domain);
}
EXPORT_SYMBOL_GPL(async_synchronize_full_domain);

void async_synchronize_full(void)
{
    async_synchronize_full_domain(NULL);
}
EXPORT_SYMBOL_GPL(async_synchronize_full);
