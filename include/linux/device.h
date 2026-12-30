/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DEVICE_H_
#define _LINUX_DEVICE_H_
#include <linux/device/driver.h>
#include <linux/pm.h>
#include <linux/numa.h>
#include <linux/kref.h>
#include <linux/workqueue_types.h>
#include <linux/dev_printk.h>
#include <linux/device/class.h>
#include <linux/kdev_t.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/uidgid.h>
#include <linux/mutex.h>

struct dev_msi_info {
    struct irq_domain *domain;
    struct msi_device_data *data;
};
struct resource;
void __iomem *devm_ioremap_resource(struct device *dev, const struct resource *res);

struct device_attribute {
    struct attribute attr;
    ssize_t (*show)(struct device *, struct device_attribute *, char *);
    ssize_t (*store)(struct device *, struct device_attribute *, const char *, size_t);
};
extern struct kobject *dev_char_kobj, *dev_block_kobj;
int device_create_file(struct device *dev, const struct device_attribute *attr);
bool device_remove_file_self(struct device *dev, const struct device_attribute *attr);
void device_remove_file(struct device *dev, const struct device_attribute *attr);
int device_create_bin_file(struct device *dev, const struct bin_attribute *attr);
void device_remove_bin_file(struct device *dev, const struct bin_attribute *attr);
int device_add_groups(struct device *dev, const struct attribute_group * const *groups);
void device_remove_groups(struct device *dev, const struct attribute_group * const *groups);
int device_add_group(struct device *dev, const struct attribute_group *group);
void device_remove_group(struct device *dev, const struct attribute_group *group);

#define DEVICE_ATTR(_name, _mode, _show, _store) \
    struct device_attribute dev_attr_##_name = __ATTR(_name, _mode, _show, _store)
#define DEVICE_ATTR_RO(_name) struct device_attribute dev_attr_##_name = __ATTR_RO(_name)
#define DEVICE_ATTR_WO(_name) struct device_attribute dev_attr_##_name = __ATTR_WO(_name)
#define DEVICE_ATTR_RW(_name) struct device_attribute dev_attr_##_name = __ATTR_RW(_name)
#define kobj_to_dev(kobj_ptr) container_of(kobj_ptr, struct device, kobj)

struct device_type {
    const struct dev_pm_ops *pm;
    const char *name;
    const struct attribute_group **groups;
    int (*uevent)(const struct device *, struct kobj_uevent_env *);
    char *(*devnode)(const struct device *, umode_t *, kuid_t *, kgid_t *);
    void (*release)(struct device *dev);
};

enum device_link_state {
    DL_STATE_NONE = -1, DL_STATE_DORMANT, DL_STATE_AVAILABLE, DL_STATE_CONSUMER_PROBE,
    DL_STATE_ACTIVE, DL_STATE_SUPPLIER_UNBIND,
};
enum dl_dev_state {
    DL_DEV_NO_DRIVER, DL_DEV_PROBING, DL_DEV_DRIVER_BOUND, DL_DEV_UNBINDING,
};
#define DL_FLAG_STATELESS BIT(0)
#define DL_FLAG_AUTOREMOVE_CONSUMER BIT(1)
#define DL_FLAG_PM_RUNTIME BIT(2)
#define DL_FLAG_RPM_ACTIVE BIT(3)
#define DL_FLAG_AUTOREMOVE_SUPPLIER BIT(4)
#define DL_FLAG_AUTOPROBE_CONSUMER BIT(5)
#define DL_FLAG_MANAGED BIT(6)
#define DL_FLAG_SYNC_STATE_ONLY BIT(7)
#define DL_FLAG_INFERRED BIT(8)
#define DL_FLAG_CYCLE BIT(9)

struct dev_links_info {
    struct list_head suppliers, consumers, defer_sync;
    enum dl_dev_state status;
};
struct device_dma_parameters {
    unsigned int max_segment_size, min_align_mask;
    unsigned long segment_boundary_mask;
};

struct device {
    struct device *parent;
    const struct device_type *type;
    const char *init_name;
    const struct bus_type *bus;
    const struct class *class;
    dev_t devt;
    const struct attribute_group **groups;
    struct device_driver *driver;
    void *driver_data;
    void *platform_data;
    struct fwnode_handle *fwnode;
    struct list_head dma_pools;
    struct device_dma_parameters *dma_parms;
    uint64_t *dma_mask;
    uint64_t coherent_dma_mask, bus_dma_limit;
    void (*release)(struct device *dev);
    struct mutex mutex;
    spinlock_t devres_lock;
    struct devres_node *devres;
    struct kobject kobj;
    struct dev_pm_info power;
    struct dev_pm_domain *pm_domain;
    struct device_private *p;
    struct dev_msi_info msi;
    struct dev_links_info links;
    bool state_synced;
};

static inline void device_enable_async_suspend(struct device *dev) { dev->power.async_suspend = true; }
static inline void device_disable_async_suspend(struct device *dev) { dev->power.async_suspend = false; }
static inline bool device_async_suspend_enabled(struct device *dev) { return dev->power.async_suspend; }
static inline void dev_pm_set_driver_flags(struct device *dev, u32 flags) { dev->power.driver_flags = flags; }
static inline bool dev_pm_test_driver_flags(const struct device *dev, u32 flags)
{
    return (dev->power.driver_flags & flags) == flags;
}

#include <linux/pm_wakeup.h>

struct device_link {
    struct device *supplier;
    struct list_head s_node;
    struct device *consumer;
    struct list_head c_node;
    struct device link_dev;
    enum device_link_state status;
    u32 flags;
    refcount_t rpm_active;
    struct kref kref;
    struct work_struct rm_work;
    bool supplier_preactivated;
};

/** Track a dependency through probe, driver unbind and device removal. */
struct device_link *device_link_add(struct device *consumer, struct device *supplier, u32 flags);
void device_link_del(struct device_link *link);
void device_link_remove(void *consumer, struct device *supplier);
void device_link_wait_removal(void);

void device_set_node(struct device *dev, struct fwnode_handle *fwnode);
void set_primary_fwnode(struct device *dev, struct fwnode_handle *fwnode);
void set_secondary_fwnode(struct device *dev, struct fwnode_handle *fwnode);

static inline struct irq_domain *dev_get_msi_domain(const struct device *dev)
{
    return dev->msi.domain;
}
static inline void dev_set_msi_domain(struct device *dev, struct irq_domain *domain)
{
    dev->msi.domain = domain;
}

static inline unsigned int dev_get_uevent_suppress(const struct device *dev)
{
    return dev->kobj.uevent_suppress;
}
static inline void dev_set_uevent_suppress(struct device *dev, int suppress)
{
    dev->kobj.uevent_suppress = !!suppress;
}
static inline void device_lock(struct device *dev) { mutex_lock(&dev->mutex); }
static inline int device_lock_interruptible(struct device *dev) { return mutex_lock_interruptible(&dev->mutex); }
static inline int device_trylock(struct device *dev) { return mutex_trylock(&dev->mutex); }
static inline void device_unlock(struct device *dev) { mutex_unlock(&dev->mutex); }
const char *dev_driver_string(const struct device *dev);
static inline int dev_to_node(const struct device *dev) { (void)dev; return NUMA_NO_NODE; }
static inline const char *dev_name(const struct device *dev) { return dev->init_name ? dev->init_name : kobject_name(&dev->kobj); }
static inline void *dev_get_platdata(const struct device *dev) { return dev->platform_data; }
static inline void *dev_get_drvdata(const struct device *dev) { return dev->driver_data; }
static inline void dev_set_drvdata(struct device *dev, void *data) { dev->driver_data = data; }
static inline bool device_is_registered(const struct device *dev) { return dev->kobj.state_in_sysfs; }
bool device_is_bound(struct device *dev);
int device_driver_attach(const struct device_driver *drv, struct device *dev);
int device_bind_driver(struct device *dev);
int driver_attach(const struct device_driver *drv);
int device_for_each_child(struct device *parent, void *data, int (*fn)(struct device *, void *));
int device_for_each_child_reverse(struct device *parent, void *data, int (*fn)(struct device *, void *));
int device_for_each_child_reverse_from(struct device *parent, struct device *from,
                                        const void *data, int (*fn)(struct device *, const void *));
struct device *device_find_child(struct device *parent, void *data, int (*match)(struct device *, void *));
struct device *device_find_child_by_name(struct device *parent, const char *name);
struct device *device_find_any_child(struct device *parent);

/* Registration consumes no caller reference. Call put_device() on add
 * failure and device_unregister() exactly once after a successful add. */
void device_initialize(struct device *dev);
int dev_set_name(struct device *dev, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
struct device *device_create(const struct class *cls, struct device *parent, dev_t devt,
                             void *drvdata, const char *fmt, ...) __attribute__((format(printf, 5, 6)));
struct device *device_create_with_groups(const struct class *cls, struct device *parent,
                                         dev_t devt, void *drvdata,
                                         const struct attribute_group **groups,
                                         const char *fmt, ...) __attribute__((format(printf, 6, 7)));
void device_destroy(const struct class *cls, dev_t devt);
int device_add(struct device *dev);
void device_del(struct device *dev);
const char *device_get_devnode(const struct device *dev, umode_t *mode,
                               kuid_t *uid, kgid_t *gid, const char **tmp);
int device_register(struct device *dev);
void device_unregister(struct device *dev);
/// Quiesce all devices in reverse registration order before system shutdown.
void device_shutdown(void);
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
void *devm_kmemdup(struct device *dev, const void *src, size_t len, gfp_t gfp);
char *devm_kstrdup(struct device *dev, const char *src, gfp_t gfp);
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
