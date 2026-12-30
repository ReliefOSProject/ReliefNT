/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/errno.h>
#include <reliefnt/export.h>
#include <linux/slab.h>

/* Newest first. A resource is either caller-owned or belongs to one
 * device. Detach it under the lock before invoking its release callback. */
struct devres_node {
    struct devres_node *next;
    dr_release_t release;
    unsigned char data[] __attribute__((aligned(16)));
};

static struct devres_node *node_of(void *res)
{
    return (struct devres_node *)((unsigned char *)res - offsetof(struct devres_node, data));
}

void *__devres_alloc_node(dr_release_t release, size_t size, gfp_t flags, int nid, const char *name)
{
    /* The native heap does not sleep and has a single allocation domain. */
    (void)nid;
    (void)name;
    if (!release || size > SIZE_MAX - sizeof(struct devres_node))
        return NULL;
    struct devres_node *node = kmalloc(sizeof(*node) + size, flags);
    if (!node)
        return NULL;
    node->release = release;
    node->next = NULL;
    __builtin_memset(node->data, 0, size);
    return node->data;
}
EXPORT_SYMBOL(__devres_alloc_node);

void devres_free(void *res)
{
    if (res)
        kfree(node_of(res));
}
EXPORT_SYMBOL(devres_free);

void devres_add(struct device *dev, void *res)
{
    struct devres_node *node = node_of(res);
    uint64_t flags;
    spin_lock_irqsave(&dev->devres_lock, flags);
    node->next = dev->devres;
    dev->devres = node;
    spin_unlock_irqrestore(&dev->devres_lock, flags);
}
EXPORT_SYMBOL(devres_add);

static void *find_resource(struct device *dev, dr_release_t release, dr_match_t match,
                           void *data, bool remove)
{
    uint64_t flags;
    spin_lock_irqsave(&dev->devres_lock, flags);
    struct devres_node **link = &dev->devres;
    while (*link) {
        struct devres_node *node = *link;
        if (node->release == release && (!match || match(dev, node->data, data))) {
            if (remove)
                *link = node->next;
            spin_unlock_irqrestore(&dev->devres_lock, flags);
            return node->data;
        }
        link = &node->next;
    }
    spin_unlock_irqrestore(&dev->devres_lock, flags);
    return NULL;
}

void *devres_find(struct device *dev, dr_release_t release, dr_match_t match, void *data)
{
    return find_resource(dev, release, match, data, false);
}
EXPORT_SYMBOL(devres_find);

void *devres_remove(struct device *dev, dr_release_t release, dr_match_t match, void *data)
{
    return find_resource(dev, release, match, data, true);
}
EXPORT_SYMBOL(devres_remove);

int devres_destroy(struct device *dev, dr_release_t release, dr_match_t match, void *data)
{
    void *res = devres_remove(dev, release, match, data);
    if (!res)
        return -ENOENT;
    devres_free(res);
    return 0;
}
EXPORT_SYMBOL(devres_destroy);

int devres_release(struct device *dev, dr_release_t release, dr_match_t match, void *data)
{
    void *res = devres_remove(dev, release, match, data);
    if (!res)
        return -ENOENT;
    release(dev, res);
    devres_free(res);
    return 0;
}
EXPORT_SYMBOL(devres_release);

int devres_release_all(struct device *dev)
{
    uint64_t flags;
    spin_lock_irqsave(&dev->devres_lock, flags);
    struct devres_node *node = dev->devres;
    dev->devres = NULL;
    spin_unlock_irqrestore(&dev->devres_lock, flags);
    int count = 0;
    while (node) {
        struct devres_node *next = node->next;
        node->release(dev, node->data);
        kfree(node);
        node = next;
        ++count;
    }
    return count;
}
EXPORT_SYMBOL(devres_release_all);

struct devm_action {
    void (*action)(void *);
    void *data;
};

static void release_action(struct device *dev, void *res)
{
    (void)dev;
    struct devm_action *action = res;
    action->action(action->data);
}

static int match_action(struct device *dev, void *res, void *data)
{
    (void)dev;
    const struct devm_action *a = res, *b = data;
    return a->action == b->action && a->data == b->data;
}

int __devm_add_action(struct device *dev, void (*action)(void *), void *data, const char *name)
{
    (void)name;
    if (!dev || !action)
        return -EINVAL;
    struct devm_action *entry = devres_alloc(release_action, sizeof(*entry), GFP_KERNEL);
    if (!entry)
        return -ENOMEM;
    *entry = (struct devm_action){action, data};
    devres_add(dev, entry);
    return 0;
}
EXPORT_SYMBOL(__devm_add_action);

void devm_remove_action(struct device *dev, void (*action)(void *), void *data)
{
    struct devm_action key = {action, data};
    (void)devres_destroy(dev, release_action, match_action, &key);
}
EXPORT_SYMBOL(devm_remove_action);

void devm_release_action(struct device *dev, void (*action)(void *), void *data)
{
    struct devm_action key = {action, data};
    (void)devres_release(dev, release_action, match_action, &key);
}
EXPORT_SYMBOL(devm_release_action);

static void release_memory(struct device *dev, void *res)
{
    (void)dev;
    (void)res;
}

static int match_memory(struct device *dev, void *res, void *data)
{
    (void)dev;
    return res == data;
}

void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags)
{
    if (!size)
        return ZERO_SIZE_PTR;
    void *ptr = devres_alloc(release_memory, size, flags);
    if (ptr)
        devres_add(dev, ptr);
    return ptr;
}
EXPORT_SYMBOL(devm_kmalloc);

void devm_kfree(struct device *dev, const void *ptr)
{
    if (ptr && ptr != ZERO_SIZE_PTR)
        (void)devres_destroy(dev, release_memory, match_memory, (void *)ptr);
}
EXPORT_SYMBOL(devm_kfree);

void *devm_kmemdup(struct device *dev, const void *src, size_t len, gfp_t gfp)
{
    void *copy = devm_kmalloc(dev, len, gfp);
    if (copy && len) __builtin_memcpy(copy, src, len);
    return copy;
}
EXPORT_SYMBOL_GPL(devm_kmemdup);

char *devm_kstrdup(struct device *dev, const char *src, gfp_t gfp)
{
    return src ? devm_kmemdup(dev, src, __builtin_strlen(src) + 1, gfp) : NULL;
}
EXPORT_SYMBOL_GPL(devm_kstrdup);
