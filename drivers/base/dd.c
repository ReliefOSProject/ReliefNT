/* SPDX-License-Identifier: Apache-2.0 */
#include "base.h"
#include "power/power.h"
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/async.h>
#include <linux/errno.h>
#include <linux/export.h>

static int driver_sysfs_add(struct device *dev)
{
    if (!dev->driver->p) return -ENODEV;
    bus_notify(dev, BUS_NOTIFY_BIND_DRIVER);
    struct kobject *driver = &dev->driver->p->kobj;
    int rc = sysfs_create_link(driver, &dev->kobj, dev_name(dev));
    if (!rc) {
        rc = sysfs_create_link(&dev->kobj, driver, "driver");
        if (rc) sysfs_remove_link(driver, dev_name(dev));
    }
    return rc;
}

static void driver_sysfs_remove(struct device *dev)
{
    if (!dev->driver->p) return;
    struct kobject *driver = &dev->driver->p->kobj;
    sysfs_delete_link(driver, &dev->kobj, dev_name(dev));
    sysfs_delete_link(&dev->kobj, driver, "driver");
}

static LIST_HEAD(deferred_probe_pending_list);
static LIST_HEAD(deferred_probe_active_list);
static DEFINE_MUTEX(deferred_probe_mutex);

static void deferred_probe_work_func(struct work_struct *work)
{
    (void)work;
    mutex_lock(&deferred_probe_mutex);
    while (!list_empty(&deferred_probe_active_list)) {
        struct device_private *p = list_first_entry(&deferred_probe_active_list,
                                                    struct device_private, deferred_probe);
        struct device *dev = get_device(p->device);
        list_del_init(&p->deferred_probe);
        mutex_unlock(&deferred_probe_mutex);
        bus_probe_device(dev);
        put_device(dev);
        mutex_lock(&deferred_probe_mutex);
    }
    mutex_unlock(&deferred_probe_mutex);
}
static DECLARE_WORK(deferred_probe_work, deferred_probe_work_func);

void driver_deferred_probe_add(struct device *dev)
{
    mutex_lock(&deferred_probe_mutex);
    if (!dev->p->dead && list_empty(&dev->p->deferred_probe))
        list_add_tail(&dev->p->deferred_probe, &deferred_probe_pending_list);
    mutex_unlock(&deferred_probe_mutex);
}

void driver_deferred_probe_del(struct device *dev)
{
    mutex_lock(&deferred_probe_mutex);
    list_del_init(&dev->p->deferred_probe);
    mutex_unlock(&deferred_probe_mutex);
}

/** @brief A node joins the driver's list only after probe and group creation succeed. */
bool device_is_bound(struct device *dev)
{
    return dev && dev->p && klist_node_attached(&dev->p->knode_driver);
}
EXPORT_SYMBOL_GPL(device_is_bound);

static void driver_deferred_probe_trigger(void)
{
    mutex_lock(&deferred_probe_mutex);
    bool retry = !list_empty(&deferred_probe_pending_list);
    list_splice_tail_init(&deferred_probe_pending_list, &deferred_probe_active_list);
    mutex_unlock(&deferred_probe_mutex);
    if (retry) schedule_work(&deferred_probe_work);
}

static void driver_bound(struct device *dev)
{
    kfree(dev->p->deferred_probe_reason);
    dev->p->deferred_probe_reason = NULL;
    klist_add_tail(&dev->p->knode_driver, &dev->driver->p->klist_devices);
    device_links_driver_bound(dev);
    driver_deferred_probe_del(dev);
    driver_deferred_probe_trigger();
    bus_notify(dev, BUS_NOTIFY_BOUND_DRIVER);
    kobject_uevent(&dev->kobj, KOBJ_BIND);
}

/** @brief Bind an already claimed device with its device lock held. */
int device_bind_driver(struct device *dev)
{
    if (!dev || !dev->driver || !dev->p || dev->p->dead) return -ENODEV;
    if (device_is_bound(dev)) return -EBUSY;
    int ret = driver_sysfs_add(dev);
    if (!ret) driver_bound(dev);
    return ret;
}
EXPORT_SYMBOL_GPL(device_bind_driver);

static void device_remove(struct device *dev)
{
    if (dev->bus && dev->bus->remove) dev->bus->remove(dev);
    else if (dev->driver->remove) (void)dev->driver->remove(dev);
}

static void device_unbind_cleanup(struct device *dev)
{
    devres_release_all(dev);
    if (dev->pm_domain && dev->pm_domain->dismiss) dev->pm_domain->dismiss(dev);
    pm_runtime_reinit(dev);
    device_links_driver_cleanup(dev);
    dev->driver_data = NULL;
    dev->driver = NULL;
}

/* A positive result represents the probe callback declining a match.
 * Internal errors remain negative so a bus walk can distinguish them. */
static int really_probe(const struct device_driver *drv, struct device *dev)
{
    if (!device_is_registered(dev) || dev->p->dead || !drv->p || drv->bus != dev->bus)
        return -ENODEV;
    if (dev->driver || device_is_bound(dev)) return -EBUSY;
    int ret = device_links_check_suppliers(dev);
    if (ret)
        return ret;
    dev->driver = (struct device_driver *)drv;
    if (dev->pm_domain && dev->pm_domain->activate) {
        ret = dev->pm_domain->activate(dev);
        if (ret) goto cleanup;
    }
    ret = driver_sysfs_add(dev);
    if (ret) goto cleanup;
    ret = dev->bus->probe ? dev->bus->probe(dev) : drv->probe ? drv->probe(dev) : 0;
    if (ret) {
        ret = -ret;
        goto unlink;
    }
    ret = device_add_groups(dev, drv->dev_groups);
    if (ret) {
        device_remove(dev);
        goto unlink;
    }
    if (dev->pm_domain && dev->pm_domain->sync) dev->pm_domain->sync(dev);
    driver_bound(dev);
    return 0;
unlink:
    driver_sysfs_remove(dev);
cleanup:
    bus_notify(dev, BUS_NOTIFY_DRIVER_NOT_BOUND);
    device_links_unbind_consumers(dev);
    device_unbind_cleanup(dev);
    return ret;
}

static DECLARE_WAIT_QUEUE_HEAD(probe_waitqueue);
static atomic_t probe_count = ATOMIC_INIT(0);
static bool defer_all_probes;

bool driver_probe_done(void)
{
    return !atomic_read(&probe_count);
}

void wait_for_device_probe(void)
{
    flush_work(&deferred_probe_work);
    wait_event(probe_waitqueue, !atomic_read(&probe_count));
    async_synchronize_full();
}
EXPORT_SYMBOL_GPL(wait_for_device_probe);

void device_block_probing(void)
{
    __atomic_store_n(&defer_all_probes, true, __ATOMIC_SEQ_CST);
    wait_for_device_probe();
}

void device_unblock_probing(void)
{
    __atomic_store_n(&defer_all_probes, false, __ATOMIC_SEQ_CST);
    driver_deferred_probe_trigger();
}

static int __driver_probe_device(const struct device_driver *drv, struct device *dev)
{
    if (!device_is_registered(dev) || dev->p->dead) return -ENODEV;
    if (dev->driver) return -EBUSY;
    atomic_inc(&probe_count);
    if (__atomic_load_n(&defer_all_probes, __ATOMIC_SEQ_CST)) {
        if (atomic_dec_and_test(&probe_count)) wake_up_all(&probe_waitqueue);
        return -EPROBE_DEFER;
    }
    pm_runtime_get_suppliers(dev);
    if (dev->parent) pm_runtime_get_sync(dev->parent);
    pm_runtime_barrier(dev);
    int ret = really_probe(drv, dev);
    if (dev->parent) pm_runtime_put(dev->parent);
    pm_runtime_put_suppliers(dev);
    if (atomic_dec_and_test(&probe_count)) wake_up_all(&probe_waitqueue);
    return ret;
}

int driver_probe_device(const struct device_driver *drv, struct device *dev)
{
    int ret = __driver_probe_device(drv, dev);
    if (ret == EPROBE_DEFER || ret == -EPROBE_DEFER) driver_deferred_probe_add(dev);
    return ret;
}

struct device_attach_data {
    struct device *dev;
    bool check_async, want_async;
    const struct device_driver *async_driver;
};

static int __device_attach_driver(struct device_driver *drv, void *data)
{
    struct device_attach_data *ctx = data;
    struct device *dev = ctx->dev;
    int rc = driver_match_device(drv, dev);
    if (rc == -EPROBE_DEFER)
        driver_deferred_probe_add(dev);
    if (rc <= 0)
        return rc;
    bool async = drv->probe_type == PROBE_PREFER_ASYNCHRONOUS;
    if (ctx->check_async && async != ctx->want_async) {
        if (async)
            ctx->async_driver = drv;
        return 0;
    }
    rc = driver_probe_device(drv, dev);
    return rc > 0 ? 0 : rc ? rc : 1;
}

static void __device_attach_async_helper(void *data, async_cookie_t cookie)
{
    (void)cookie;
    struct device *dev = data;
    struct device_attach_data ctx = { .dev = dev, .check_async = true, .want_async = true };
    device_lock(dev);
    dev->p->async_driver = NULL;
    /* A driver may have been unregistered while queued. Walk the live bus
     * list with klist references instead of dereferencing a saved driver. */
    if (!dev->p->dead && !dev->driver && device_is_registered(dev))
        bus_for_each_drv(dev->bus, NULL, &ctx, __device_attach_driver);
    device_unlock(dev);
    put_device(dev);
}

static bool schedule_async_probe(struct device *dev, const struct device_driver *drv)
{
    if (dev->p->async_driver)
        return true;
    dev->p->async_driver = drv;
    get_device(dev);
    if (async_schedule_dev_nocall(__device_attach_async_helper, dev))
        return true;
    dev->p->async_driver = NULL;
    put_device(dev);
    return false;
}

static int __device_attach(struct device *dev, bool allow_async)
{
    if (!dev || !device_is_registered(dev))
        return -ENODEV;
    int rc = 0;
    device_lock(dev);
    if (dev->p->dead)
        goto out;
    if (dev->driver) {
        if (device_is_bound(dev) || !device_bind_driver(dev))
            rc = 1;
        else
            dev->driver = NULL;
    } else if (dev->bus) {
        struct device_attach_data ctx = { .dev = dev, .check_async = allow_async };
        rc = bus_for_each_drv(dev->bus, NULL, &ctx, __device_attach_driver);
        if (!rc && ctx.async_driver && !schedule_async_probe(dev, ctx.async_driver)) {
            ctx.want_async = true;
            rc = bus_for_each_drv(dev->bus, NULL, &ctx, __device_attach_driver);
        }
    }
out:
    device_unlock(dev);
    return rc;
}

void device_initial_probe(struct device *dev)
{
    __device_attach(dev, true);
}

int device_attach(struct device *dev)
{
    return __device_attach(dev, false);
}
EXPORT_SYMBOL_GPL(device_attach);

int device_driver_attach(const struct device_driver *drv, struct device *dev)
{
    if (!dev || !drv || !dev->bus) return -EINVAL;
    device_lock(dev);
    int rc = __driver_probe_device(drv, dev);
    device_unlock(dev);
    return rc > 0 ? -rc : rc;
}
EXPORT_SYMBOL_GPL(device_driver_attach);

static int __driver_attach(struct device *dev, void *data)
{
    const struct device_driver *drv = data;
    int rc = driver_match_device(drv, dev);
    if (rc == -EPROBE_DEFER) {
        driver_deferred_probe_add(dev);
        return 0;
    }
    if (rc <= 0) return rc;
    device_lock(dev);
    if (!dev->driver && !dev->p->dead &&
        (drv->probe_type != PROBE_PREFER_ASYNCHRONOUS || !schedule_async_probe(dev, drv)))
        (void)driver_probe_device(drv, dev);
    device_unlock(dev);
    return 0;
}

int driver_attach(const struct device_driver *drv)
{
    return bus_for_each_dev(drv->bus, NULL, (void *)drv, __driver_attach);
}
EXPORT_SYMBOL_GPL(driver_attach);

int device_driver_unbind(struct device *dev, struct device_driver *drv)
{
    int rc = -ENODEV;
    device_lock(dev);
    if (dev->driver && (!drv || drv == dev->driver)) {
        struct device_driver *driver = dev->driver;
        pm_runtime_get_sync(dev);
        while (device_links_busy(dev)) {
            device_unlock(dev);
            device_links_unbind_consumers(dev);
            device_lock(dev);
            if (dev->driver != driver) {
                pm_runtime_put(dev);
                goto out;
            }
        }
        driver_sysfs_remove(dev);
        bus_notify(dev, BUS_NOTIFY_UNBIND_DRIVER);
        device_remove_groups(dev, dev->driver->dev_groups);
        pm_runtime_put_sync(dev);
        device_remove(dev);
        device_unbind_cleanup(dev);
        klist_del(&dev->p->knode_driver);
        bus_notify(dev, BUS_NOTIFY_UNBOUND_DRIVER);
        kobject_uevent(&dev->kobj, KOBJ_UNBIND);
        rc = 0;
    }
out:
    device_unlock(dev);
    return rc;
}

void device_release_driver(struct device *dev)
{
    if (dev) (void)device_driver_unbind(dev, NULL);
}
EXPORT_SYMBOL_GPL(device_release_driver);

void driver_detach(struct device_driver *drv)
{
    struct klist_iter iter;
    struct klist_node *n;
    klist_iter_init(&drv->p->klist_devices, &iter);
    while ((n = klist_prev(&iter)))
        device_driver_unbind(to_device_private_driver(n)->device, drv);
    klist_iter_exit(&iter);
}
