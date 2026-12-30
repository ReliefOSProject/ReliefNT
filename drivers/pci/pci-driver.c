/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/pm_runtime.h>
#include <asm/pci_x86.h>
#include <linux/init.h>
#include <linux/compiler.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/export.h>
#include <linux/slab.h>

static bool id_matches(uint32_t match, uint16_t value)
{
    return match == (uint32_t)PCI_ANY_ID || match == value;
}

static bool pci_match_one_device(const struct pci_device_id *id, const struct pci_dev *dev)
{
    return id_matches(id->vendor, dev->vendor) && id_matches(id->device, dev->device) &&
           id_matches(id->subvendor, dev->subsystem_vendor) &&
           id_matches(id->subdevice, dev->subsystem_device) &&
           !((dev->class ^ id->class) & id->class_mask);
}

const struct pci_device_id *pci_match_id(const struct pci_device_id *ids, struct pci_dev *pdev)
{
    if (!ids || !pdev) return NULL;
    for (; ids->vendor || ids->subvendor || ids->class_mask; ++ids)
        if (pci_match_one_device(ids, pdev)) return ids;
    return NULL;
}
EXPORT_SYMBOL(pci_match_id);

struct pci_dynid {
    struct list_head node;
    struct pci_device_id id;
};

int pci_add_dynid(struct pci_driver *drv, unsigned int vendor, unsigned int device,
                  unsigned int subvendor, unsigned int subdevice, unsigned int class,
                  unsigned int class_mask, unsigned long driver_data)
{
    struct pci_dynid *dyn = kzalloc(sizeof(*dyn), GFP_KERNEL);
    if (!dyn) return -ENOMEM;
    dyn->id = (struct pci_device_id){ PCI_DEVICE_SUB(vendor, device, subvendor, subdevice),
        .class = class, .class_mask = class_mask, .driver_data = driver_data };
    spin_lock(&drv->dynids.lock);
    list_add_tail(&dyn->node, &drv->dynids.list);
    spin_unlock(&drv->dynids.lock);
    return driver_attach(&drv->driver);
}
EXPORT_SYMBOL_GPL(pci_add_dynid);

static const struct pci_device_id pci_device_id_any = { PCI_DEVICE(PCI_ANY_ID, PCI_ANY_ID) };

static const struct pci_device_id *pci_match_device(struct pci_driver *drv, struct pci_dev *dev,
                                                   struct pci_device_id *snapshot)
{
    if (dev->driver_override && strcmp(dev->driver_override, drv->name)) return NULL;
    struct pci_dynid *dyn;
    spin_lock(&drv->dynids.lock);
    list_for_each_entry(dyn, &drv->dynids.list, node) {
        if (pci_match_one_device(&dyn->id, dev)) {
            *snapshot = dyn->id;
            spin_unlock(&drv->dynids.lock);
            return snapshot;
        }
    }
    spin_unlock(&drv->dynids.lock);
    const struct pci_device_id *id = drv->id_table;
    while ((id = pci_match_id(id, dev))) {
        if (dev->driver_override || !id->override_only) return id;
        ++id;
    }
    return dev->driver_override ? &pci_device_id_any : NULL;
}

static ssize_t new_id_store(struct device_driver *driver, const char *buf, size_t count)
{
    struct pci_driver *drv = to_pci_driver(driver);
    u32 vendor, device, sv = PCI_ANY_ID, sd = PCI_ANY_ID, cls = 0, mask = 0;
    unsigned long data = 0;
    int fields = sscanf(buf, "%x %x %x %x %x %x %lx", &vendor, &device, &sv, &sd,
                        &cls, &mask, &data);
    if (fields < 2) return -EINVAL;
    if (fields < 7) {
        struct pci_dev *test = kzalloc(sizeof(*test), GFP_KERNEL);
        if (!test) return -ENOMEM;
        test->vendor = vendor;
        test->device = device;
        test->subsystem_vendor = sv;
        test->subsystem_device = sd;
        test->class = cls;
        struct pci_device_id dyn;
        bool duplicate = pci_match_device(drv, test, &dyn) != NULL;
        kfree(test);
        if (duplicate) return -EEXIST;
    }
    if (drv->id_table) {
        const struct pci_device_id *id;
        for (id = drv->id_table; id->vendor || id->subvendor || id->class_mask; ++id)
            if (id->driver_data == data) break;
        if (!id->vendor && !id->subvendor && !id->class_mask) return -EINVAL;
    }
    int rc = pci_add_dynid(drv, vendor, device, sv, sd, cls, mask, data);
    return rc ? rc : (ssize_t)count;
}
static DRIVER_ATTR_WO(new_id);

static ssize_t remove_id_store(struct device_driver *driver, const char *buf, size_t count)
{
    struct pci_driver *drv = to_pci_driver(driver);
    u32 vendor, device, sv = PCI_ANY_ID, sd = PCI_ANY_ID, cls = 0, mask = 0;
    if (sscanf(buf, "%x %x %x %x %x %x", &vendor, &device, &sv, &sd, &cls, &mask) < 2)
        return -EINVAL;
    struct pci_dynid *entry, *removed = NULL;
    spin_lock(&drv->dynids.lock);
    list_for_each_entry(entry, &drv->dynids.list, node) {
        struct pci_device_id *id = &entry->id;
        if (id->vendor != vendor || id->device != device || ((cls ^ id->class) & mask))
            continue;
        if ((sv != (u32)PCI_ANY_ID && sv != id->subvendor) || (sd != (u32)PCI_ANY_ID && sd != id->subdevice))
            continue;
        list_del(&entry->node);
        removed = entry;
        break;
    }
    spin_unlock(&drv->dynids.lock);
    if (!removed) return -ENODEV;
    kfree(removed);
    return count;
}
static DRIVER_ATTR_WO(remove_id);
static struct attribute *pci_drv_attrs[] = { &driver_attr_new_id.attr, &driver_attr_remove_id.attr, NULL };
ATTRIBUTE_GROUPS(pci_drv);

static int pci_bus_match(struct device *dev, const struct device_driver *driver)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    struct pci_device_id id;
    return pdev->match_driver && pci_match_device(to_pci_driver(driver), pdev, &id);
}

static int pci_bus_probe(struct device *dev)
{
    struct pci_driver *driver = to_pci_driver(dev->driver);
    struct pci_dev *pdev = to_pci_dev(dev);
    struct pci_device_id dyn;
    const struct pci_device_id *id = pci_match_device(driver, pdev, &dyn);
    if (!id || !driver->probe || pci_dev_is_disconnected(pdev))
        return -ENODEV;
    pm_runtime_get_sync(dev);
    pdev->driver = driver;
    int ret = driver->probe(pdev, id);
    if (ret) {
        pdev->driver = NULL;
        pm_runtime_put_sync(dev);
    }
    return ret;
}

static void pci_bus_remove(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    if (pdev->driver->remove) {
        pm_runtime_get_sync(dev);
        pdev->driver->remove(pdev);
        pm_runtime_barrier(dev);
        pm_runtime_put_noidle(dev);
    }
    pdev->driver = NULL;
    pm_runtime_put_sync(dev);
}

static void pci_bus_shutdown(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    pm_runtime_resume(dev);
    if (pdev->driver && pdev->driver->shutdown)
        pdev->driver->shutdown(pdev);
}

static int pci_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    const struct pci_dev *pdev = to_pci_dev(dev);
    int ret = add_uevent_var(env, "PCI_CLASS=%X", pdev->class);
    if (!ret) ret = add_uevent_var(env, "PCI_ID=%04X:%04X", pdev->vendor, pdev->device);
    if (!ret) ret = add_uevent_var(env, "PCI_SUBSYS_ID=%04X:%04X",
                                   pdev->subsystem_vendor, pdev->subsystem_device);
    if (!ret) ret = add_uevent_var(env, "PCI_SLOT_NAME=%s", pci_name(pdev));
    if (!ret) ret = add_uevent_var(env,
        "MODALIAS=pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X",
        pdev->vendor, pdev->device, pdev->subsystem_vendor, pdev->subsystem_device,
        pdev->class >> 16, (pdev->class >> 8) & 255, pdev->class & 255);
    return ret;
}

/* The driver saves device-specific state before the bus can turn off config
 * access. A driver which has saved the standard state owns its transition. */
static int pci_pm_runtime_suspend(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    if (!pdev->driver) return pci_save_state(pdev);
    pdev->state_saved = false;
    int ret = pm_generic_runtime_suspend(dev);
    if (ret || pdev->state_saved) return ret;
    if (pdev->current_state != PCI_D0 && pdev->current_state != PCI_UNKNOWN) return 0;
    ret = pci_save_state(pdev);
    if (!ret && (!pci_is_bridge(pdev) || pdev->bridge_d3))
        ret = pci_finish_runtime_suspend(pdev);
    if (ret) {
        pci_back_from_sleep(pdev);
        pci_restore_state(pdev);
        pm_generic_runtime_resume(dev);
    }
    return ret;
}

static int pci_pm_restore_config(struct pci_dev *pdev)
{
    pci_power_t old = pdev->current_state;
    if (old != PCI_D0) {
        int ret = pci_power_up(pdev);
        if (ret < 0 && pdev->current_state != PCI_D0) return ret;
    }
    pci_restore_state(pdev);
    pci_enable_wake(pdev, PCI_D0, false);
    if (old == PCI_D3cold) pci_resume_bus(pdev->subordinate);
    return 0;
}

static int pci_pm_runtime_resume(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    int ret = pci_pm_restore_config(pdev);
    return ret || !pdev->driver ? ret : pm_generic_runtime_resume(dev);
}

static int pci_pm_suspend(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    pdev->state_saved = false;
    if (pdev->driver && pdev->driver->suspend)
        return pdev->driver->suspend(pdev, PMSG_SUSPEND);
    return pm_generic_suspend(dev);
}

static int pci_pm_suspend_noirq(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    int ret = pm_generic_suspend_noirq(dev);
    if (ret || pdev->state_saved) return ret;
    ret = pci_save_state(pdev);
    if (!ret && (!pci_is_bridge(pdev) || pdev->bridge_d3))
        ret = pci_prepare_to_sleep(pdev);
    return ret;
}

static int pci_pm_resume_noirq(struct device *dev)
{
    int ret = pci_pm_restore_config(to_pci_dev(dev));
    return ret ? ret : pm_generic_resume_noirq(dev);
}

static int pci_pm_resume(struct device *dev)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    if (pdev->driver && pdev->driver->resume) return pdev->driver->resume(pdev);
    return pm_generic_resume(dev);
}

static const struct dev_pm_ops pci_dev_pm_ops = {
    .prepare = pm_generic_prepare, .complete = pm_generic_complete,
    .suspend = pci_pm_suspend, .resume = pci_pm_resume,
    .suspend_late = pm_generic_suspend_late, .resume_early = pm_generic_resume_early,
    .suspend_noirq = pci_pm_suspend_noirq, .resume_noirq = pci_pm_resume_noirq,
    .freeze = pm_generic_freeze, .thaw = pm_generic_thaw,
    .freeze_late = pm_generic_freeze_late, .thaw_early = pm_generic_thaw_early,
    .freeze_noirq = pm_generic_freeze_noirq, .thaw_noirq = pm_generic_thaw_noirq,
    .poweroff = pm_generic_poweroff, .restore = pm_generic_restore,
    .poweroff_late = pm_generic_poweroff_late, .restore_early = pm_generic_restore_early,
    .poweroff_noirq = pm_generic_poweroff_noirq, .restore_noirq = pm_generic_restore_noirq,
    RUNTIME_PM_OPS(pci_pm_runtime_suspend, pci_pm_runtime_resume, pm_generic_runtime_idle)
};

const struct bus_type pci_bus_type = {
    .pm = &pci_dev_pm_ops,
    .uevent = pci_uevent, .dev_groups = pci_dev_groups, .bus_groups = pci_bus_groups,
    .drv_groups = pci_drv_groups,
    .name = "pci", .match = pci_bus_match, .probe = pci_bus_probe,
    .remove = pci_bus_remove, .shutdown = pci_bus_shutdown,
};
EXPORT_SYMBOL(pci_bus_type);

static DEFINE_MUTEX(pci_init_mutex);
static bool initialized;

int pci_init_devices(void)
{
    if (READ_ONCE(initialized)) return 0;
    mutex_lock(&pci_init_mutex);
    int rc = 0;
    if (initialized) goto out;
    rc = bus_register(&pci_bus_type);
    if (rc) goto out;
    rc = class_register(&pcibus_class);
    if (!rc) {
        rc = pcibios_init();
        if (rc) class_unregister(&pcibus_class);
    }
    if (rc) bus_unregister(&pci_bus_type);
    else WRITE_ONCE(initialized, true);
out:
    mutex_unlock(&pci_init_mutex);
    return rc;
}
subsys_initcall(pci_init_devices);

int __pci_register_driver(struct pci_driver *driver, struct module *owner, const char *name)
{
    if (!driver || !driver->name)
        return -EINVAL;
    int ret = pci_init_devices();
    if (ret)
        return ret;
    if (driver->driver.p) return -EBUSY;
    spin_lock_init(&driver->dynids.lock);
    INIT_LIST_HEAD(&driver->dynids.list);
    driver->driver.name = driver->name;
    driver->driver.groups = driver->groups;
    driver->driver.dev_groups = driver->dev_groups;
    driver->driver.bus = &pci_bus_type;
    driver->driver.owner = owner;
    driver->driver.mod_name = name;
    return driver_register(&driver->driver);
}
EXPORT_SYMBOL(__pci_register_driver);

void pci_unregister_driver(struct pci_driver *driver)
{
    if (!driver || !driver->driver.p) return;
    driver_unregister(&driver->driver);
    struct pci_dynid *dyn, *tmp;
    list_for_each_entry_safe(dyn, tmp, &driver->dynids.list, node) {
        list_del(&dyn->node);
        kfree(dyn);
    }
}
EXPORT_SYMBOL(pci_unregister_driver);
