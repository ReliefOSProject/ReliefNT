/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/ioport.h>
#include <linux/resource_ext.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <reliefnt/export.h>

struct resource ioport_resource = { .name = "PCI IO", .end = 0xffff, .flags = IORESOURCE_IO };
struct resource iomem_resource = { .name = "PCI mem", .end = UINT64_MAX, .flags = IORESOURCE_MEM };
EXPORT_SYMBOL(ioport_resource);
EXPORT_SYMBOL(iomem_resource);

static DEFINE_SPINLOCK(resource_lock);

/* Siblings are ordered by start and use inclusive endpoints. */
static struct resource *insert(struct resource *parent, struct resource *res)
{
    if (res == parent || res->parent || res->end < res->start ||
        res->start < parent->start || res->end > parent->end)
        return parent;
    struct resource **link = &parent->child;
    while (*link && (*link)->end < res->start)
        link = &(*link)->sibling;
    if (*link && (*link)->start <= res->end)
        return *link;
    res->parent = parent;
    res->sibling = *link;
    *link = res;
    return NULL;
}

int request_resource(struct resource *root, struct resource *res)
{
    unsigned long flags;
    spin_lock_irqsave(&resource_lock, flags);
    int ret = insert(root, res) ? -EBUSY : 0;
    spin_unlock_irqrestore(&resource_lock, flags);
    return ret;
}
EXPORT_SYMBOL(request_resource);

static int unlink_resource(struct resource *res)
{
    if (!res->parent || res->child)
        return -EBUSY;
    struct resource **link = &res->parent->child;
    while (*link && *link != res)
        link = &(*link)->sibling;
    if (!*link)
        return -EINVAL;
    *link = res->sibling;
    res->parent = res->sibling = NULL;
    return 0;
}

int release_resource(struct resource *res)
{
    unsigned long flags;
    spin_lock_irqsave(&resource_lock, flags);
    int ret = unlink_resource(res);
    spin_unlock_irqrestore(&resource_lock, flags);
    return ret;
}
EXPORT_SYMBOL(release_resource);

/* Removing a container must not invalidate live children owned by a
 * different device. Promote them in place, preserving interval order. */
int remove_resource(struct resource *res)
{
    unsigned long flags;
    int ret = -EINVAL;
    spin_lock_irqsave(&resource_lock, flags);
    if (res->parent) {
        struct resource **link = &res->parent->child;
        while (*link && *link != res)
            link = &(*link)->sibling;
        if (*link) {
            for (struct resource *child = res->child; child; child = child->sibling) {
                child->parent = res->parent;
                *link = child;
                link = &child->sibling;
            }
            *link = res->sibling;
            res->child = res->sibling = res->parent = NULL;
            ret = 0;
        }
    }
    spin_unlock_irqrestore(&resource_lock, flags);
    return ret;
}
EXPORT_SYMBOL(remove_resource);

struct resource *__request_region(struct resource *parent, resource_size_t start,
                                  resource_size_t size, const char *name, int extra)
{
    if (!size || size - 1 > UINT64_MAX - start)
        return NULL;
    struct resource *res = kzalloc(sizeof(*res), GFP_KERNEL);
    if (!res)
        return NULL;
    res->start = start;
    res->end = start + size - 1;
    res->name = name;
    unsigned long flags;
    spin_lock_irqsave(&resource_lock, flags);
    for (;;) {
        res->flags = resource_type(parent) | IORESOURCE_BUSY | extra;
        struct resource *conflict = insert(parent, res);
        if (!conflict)
            break;
        if (conflict == parent || (conflict->flags & IORESOURCE_BUSY) ||
            !resource_contains(conflict, res)) {
            spin_unlock_irqrestore(&resource_lock, flags);
            kfree(res);
            return NULL;
        }
        parent = conflict;
    }
    spin_unlock_irqrestore(&resource_lock, flags);
    return res;
}
EXPORT_SYMBOL(__request_region);

void __release_region(struct resource *parent, resource_size_t start, resource_size_t size)
{
    if (!size || size - 1 > UINT64_MAX - start)
        return;
    resource_size_t end = start + size - 1;
    unsigned long flags;
    spin_lock_irqsave(&resource_lock, flags);
    struct resource *res = parent->child;
    while (res && res->start <= start) {
        if (res->end < end) {
            res = res->sibling;
        } else if (!(res->flags & IORESOURCE_BUSY)) {
            res = res->child;
        } else {
            if (res->start == start && res->end == end && !unlink_resource(res)) {
                spin_unlock_irqrestore(&resource_lock, flags);
                kfree(res);
                return;
            }
            break;
        }
    }
    spin_unlock_irqrestore(&resource_lock, flags);
}
EXPORT_SYMBOL(__release_region);

struct region_devres {
    struct resource *parent;
    resource_size_t start, size;
};

static void release_managed_region(struct device *dev, void *data)
{
    (void)dev;
    struct region_devres *region = data;
    __release_region(region->parent, region->start, region->size);
}

static int match_region(struct device *dev, void *data, void *match)
{
    (void)dev;
    const struct region_devres *a = data, *b = match;
    return a->parent == b->parent && a->start == b->start && a->size == b->size;
}

struct resource *__devm_request_region(struct device *dev, struct resource *parent,
                                       resource_size_t start, resource_size_t n,
                                       const char *name)
{
    struct region_devres *region = devres_alloc(release_managed_region,
                                                sizeof(*region), GFP_KERNEL);
    if (!region)
        return NULL;
    struct resource *res = __request_region(parent, start, n, name, 0);
    if (!res) {
        devres_free(region);
        return NULL;
    }
    *region = (struct region_devres){ .parent = parent, .start = start, .size = n };
    devres_add(dev, region);
    return res;
}
EXPORT_SYMBOL(__devm_request_region);

void __devm_release_region(struct device *dev, struct resource *parent,
                           resource_size_t start, resource_size_t n)
{
    struct region_devres match = { .parent = parent, .start = start, .size = n };
    devres_release(dev, release_managed_region, match_region, &match);
}
EXPORT_SYMBOL(__devm_release_region);

/** @brief Allocate a resource list entry with optional trailing driver data. */
struct resource_entry *resource_list_create_entry(struct resource *res, size_t extra_size)
{
    if (extra_size > SIZE_MAX - sizeof(struct resource_entry)) return NULL;
    struct resource_entry *entry = kzalloc(sizeof(*entry) + extra_size, GFP_KERNEL);
    if (entry) {
        INIT_LIST_HEAD(&entry->node);
        entry->res = res ? res : &entry->__res;
    }
    return entry;
}
EXPORT_SYMBOL(resource_list_create_entry);

void resource_list_free(struct list_head *head)
{
    struct resource_entry *e, *tmp;
    resource_list_for_each_entry_safe(e, tmp, head)
        resource_list_destroy_entry(e);
}
EXPORT_SYMBOL(resource_list_free);

resource_size_t resource_alignment(struct resource *res)
{
    switch (res->flags & (IORESOURCE_SIZEALIGN | IORESOURCE_STARTALIGN)) {
    case IORESOURCE_SIZEALIGN: return resource_size(res);
    case IORESOURCE_STARTALIGN: return res->start;
    default: return 0;
    }
}

struct resource *lookup_resource(struct resource *root, resource_size_t start)
{
    unsigned long flags;
    spin_lock_irqsave(&resource_lock, flags);
    struct resource *p = root->child;
    while (p && p->start < start) p = p->sibling;
    if (p && p->start != start) p = NULL;
    spin_unlock_irqrestore(&resource_lock, flags);
    return p;
}

static bool children_fit(struct resource *res, resource_size_t start, resource_size_t end)
{
    for (struct resource *p = res->child; p; p = p->sibling)
        if (p->start < start || p->end > end) return false;
    return true;
}

int adjust_resource(struct resource *res, resource_size_t start, resource_size_t size)
{
    if (!size || size - 1 > UINT64_MAX - start) return -EINVAL;
    resource_size_t end = start + size - 1;
    unsigned long flags;
    int rc = -EBUSY;
    spin_lock_irqsave(&resource_lock, flags);
    if (res->parent) {
        if (start < res->parent->start || end > res->parent->end) goto out;
        for (struct resource *p = res->parent->child; p != res; p = p->sibling)
            if (p->end >= start) goto out;
        if (res->sibling && res->sibling->start <= end) goto out;
    }
    if (!children_fit(res, start, end)) goto out;
    res->start = start;
    res->end = end;
    rc = 0;
out:
    spin_unlock_irqrestore(&resource_lock, flags);
    return rc;
}
EXPORT_SYMBOL(adjust_resource);

/** @brief Find an aligned inclusive range and link it under the same lock. */
int allocate_resource(struct resource *root, struct resource *res, resource_size_t size,
                      resource_size_t min, resource_size_t max, resource_size_t align,
                      resource_alignf alignf, void *data)
{
    if (!res || !root || !size || root == res || (align & (align - 1))) return -EINVAL;
    if (!align) align = 1;
    unsigned long flags;
    int rc = -EBUSY;
    spin_lock_irqsave(&resource_lock, flags);
    if (res->parent && res->parent != root) goto out;
    if (min < root->start) min = root->start;
    if (max > root->end) max = root->end;
    struct resource *p = root->child;
    while (min <= max) {
        if (p == res) p = p->sibling;
        if ((!p || min < p->start) && min <= UINT64_MAX - (align - 1)) {
            struct resource gap = {
                .start = (min + align - 1) & ~(align - 1),
                .end = p && p->start <= max ? p->start - 1 : max,
                .flags = root->flags
            };
            if (gap.start <= gap.end && size - 1 <= gap.end - gap.start) {
                resource_size_t at = alignf ? alignf(data, &gap, size, align) : gap.start;
                if (at >= gap.start && at <= gap.end && size - 1 <= gap.end - at &&
                    children_fit(res, at, at + size - 1)) {
                    if (res->parent) {
                        struct resource **link = &root->child;
                        while (*link != res) link = &(*link)->sibling;
                        *link = res->sibling;
                        res->parent = res->sibling = NULL;
                    }
                    res->start = at;
                    res->end = at + size - 1;
                    rc = insert(root, res) ? -EBUSY : 0;
                    break;
                }
            }
        }
        if (!p || p->end >= max) break;
        if (min <= p->end) min = p->end + 1;
        p = p->sibling;
    }
out:
    spin_unlock_irqrestore(&resource_lock, flags);
    return rc;
}
EXPORT_SYMBOL(allocate_resource);
