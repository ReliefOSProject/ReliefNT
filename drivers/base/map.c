/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/kobj_map.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/errno.h>

/* Device number reservations and live mappings are independent. A more
 * specific range can override a default probe for the containing region. */
struct probe {
    struct probe *next;
    dev_t dev;
    unsigned long range;
    struct module *owner;
    kobj_probe_t *get;
    int (*lock)(dev_t, void *);
    void *data;
};

struct kobj_map {
    struct mutex *lock;
    struct probe *probes;
    kobj_probe_t *base;
};

struct kobj_map *kobj_map_init(kobj_probe_t *base, struct mutex *lock)
{
    struct kobj_map *domain = kzalloc(sizeof(*domain), GFP_KERNEL);
    if (!domain) return NULL;
    domain->lock = lock;
    domain->base = base;
    return domain;
}

int kobj_map(struct kobj_map *domain, dev_t start, unsigned long range, struct module *owner,
             kobj_probe_t *probe, int (*lock)(dev_t, void *), void *data)
{
    if (!domain || !range || range - 1 > UINT32_MAX - start || !probe) return -EINVAL;
    struct probe *p = kmalloc(sizeof(*p), GFP_KERNEL);
    if (!p) return -ENOMEM;
    *p = (struct probe){.dev = start, .range = range, .owner = owner, .get = probe,
                         .lock = lock, .data = data};
    mutex_lock(domain->lock);
    struct probe **link = &domain->probes;
    while (*link && (*link)->range < range) link = &(*link)->next;
    p->next = *link;
    *link = p;
    mutex_unlock(domain->lock);
    return 0;
}

void kobj_unmap(struct kobj_map *domain, dev_t start, unsigned long range)
{
    mutex_lock(domain->lock);
    struct probe **link = &domain->probes;
    while (*link && ((*link)->dev != start || (*link)->range != range)) link = &(*link)->next;
    struct probe *p = *link;
    if (p) *link = p->next;
    mutex_unlock(domain->lock);
    kfree(p);
}

/* A probe can instantiate a narrower mapping. Never retain a list entry
 * across that call and never invoke it twice for the same interval. */
struct kobject *kobj_lookup(struct kobj_map *domain, dev_t dev, int *index)
{
    if (!domain || !index) return NULL;
    unsigned long limit = ~0UL;
    bool tried_base = false;
    for (;;) {
        struct module *owner = NULL;
        kobj_probe_t *get = NULL;
        void *data = NULL;
        mutex_lock(domain->lock);
        for (struct probe *p = domain->probes; p && p->range < limit; p = p->next) {
            if (dev < p->dev || dev - p->dev >= p->range || !try_module_get(p->owner)) continue;
            if (p->lock && p->lock(dev, p->data) < 0) {
                module_put(p->owner);
                continue;
            }
            *index = dev - p->dev;
            limit = p->range;
            data = p->data;
            get = p->get;
            owner = p->owner;
            break;
        }
        mutex_unlock(domain->lock);
        if (!get && !tried_base && limit == ~0UL && dev) {
            tried_base = true;
            get = domain->base;
            *index = dev - 1;
        }
        if (!get) return NULL;
        struct kobject *obj = get(dev, index, data);
        module_put(owner);
        if (obj) return obj;
    }
}
