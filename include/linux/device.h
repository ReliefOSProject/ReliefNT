/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_DEVICE_H
#define RELIEFNT_LINUX_DEVICE_H
#include <linux/device/driver.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/kobject.h>

struct device {
    struct device *parent;
    const char *init_name;
    const struct bus_type *bus;
    struct device_driver *driver;
    void *driver_data;
    uint64_t *dma_mask;
    uint64_t coherent_dma_mask, bus_dma_limit;
    void (*release)(struct device *dev);
    spinlock_t devres_lock;
    struct devres_node *devres;
    struct device *next;
    struct kobject kobj;
    bool registered, probing, removing;
};

static inline const char *dev_name(const struct device *dev) { return dev->init_name ? dev->init_name : kobject_name(&dev->kobj); }
static inline void *dev_get_drvdata(const struct device *dev) { return dev->driver_data; }
static inline void dev_set_drvdata(struct device *dev, void *data) { dev->driver_data = data; }
static inline bool device_is_registered(const struct device *dev) { return dev->registered; }
static inline bool device_is_bound(struct device *dev) { return dev->driver && !dev->probing; }

/* Registration consumes no caller reference. Call put_device() on add
 * failure and device_unregister() exactly once after a successful add. */
void device_initialize(struct device *dev);
int device_add(struct device *dev);
void device_del(struct device *dev);
int device_register(struct device *dev);
void device_unregister(struct device *dev);
struct device *get_device(struct device *dev);
void put_device(struct device *dev);

typedef void (*dr_release_t)(struct device *dev, void *res);
typedef int (*dr_match_t)(struct device *dev, void *res, void *match_data);
void *__devres_alloc_node(dr_release_t release, size_t size, gfp_t gfp, int nid, const char *name);
#define devres_alloc(release, size, gfp) __devres_alloc_node(release, size, gfp, -1, #release)
#define devres_alloc_node(release, size, gfp, nid) __devres_alloc_node(release, size, gfp, nid, #release)
void devres_add(struct device *dev, void *res);
void devres_free(void *res);
void *devres_find(struct device *dev, dr_release_t release, dr_match_t match, void *data);
void *devres_remove(struct device *dev, dr_release_t release, dr_match_t match, void *data);
int devres_destroy(struct device *dev, dr_release_t release, dr_match_t match, void *data);
int devres_release(struct device *dev, dr_release_t release, dr_match_t match, void *data);
int devres_release_all(struct device *dev);

int __devm_add_action(struct device *dev, void (*action)(void *), void *data, const char *name);
#define devm_add_action(dev, action, data) __devm_add_action(dev, action, data, #action)
static inline int __devm_add_action_or_reset(struct device *dev, void (*action)(void *),
                                              void *data, const char *name)
{
    int ret = __devm_add_action(dev, action, data, name);
    if (ret)
        action(data);
    return ret;
}
#define devm_add_action_or_reset(dev, action, data) \
    __devm_add_action_or_reset(dev, action, data, #action)
void devm_remove_action(struct device *dev, void (*action)(void *), void *data);
void devm_release_action(struct device *dev, void (*action)(void *), void *data);
void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags);
void devm_kfree(struct device *dev, const void *ptr);
static inline void *devm_kzalloc(struct device *dev, size_t size, gfp_t flags)
{
    return devm_kmalloc(dev, size, flags | __GFP_ZERO);
}
static inline void *devm_kmalloc_array(struct device *dev, size_t count, size_t size, gfp_t flags)
{
    if (size && count > SIZE_MAX / size)
        return NULL;
    return devm_kmalloc(dev, count * size, flags);
}
static inline void *devm_kcalloc(struct device *dev, size_t count, size_t size, gfp_t flags)
{
    return devm_kmalloc_array(dev, count, size, flags | __GFP_ZERO);
}
#endif
