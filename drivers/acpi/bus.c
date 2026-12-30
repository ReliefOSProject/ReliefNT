/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/init.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <acpi/uacpi.h>
#include <uacpi/event.h>
#include <uacpi/notify.h>
#include <uacpi/namespace.h>
#include <uacpi/utilities.h>
#include "internal.h"

static bool acpi_namespace_loaded;
bool acpi_bus_initialized(void)
{
    return acpi_namespace_loaded;
}

/* Firmware companions, host windows and routes must exist before PCI probe. */
static int __init acpi_init(void)
{
    int rc = bus_register(&acpi_bus_type);
    if (rc) return rc;
    if (!acpi_os_get_root_pointer()) return 0;
    if (acpi_os_initialize()) return -ENOMEM;
    uacpi_status status = uacpi_initialize(UACPI_FLAG_BAD_CSUM_FATAL | UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL);
    if (status == UACPI_STATUS_OK) {
        acpi_ec_probe_boot();
        status = uacpi_namespace_load();
    }
    if (status != UACPI_STATUS_OK) {
        pr_warn("ACPI: namespace load failed (%s)\n", uacpi_status_to_string(status));
        return -ENODEV;
    }
    if (acpi_irq_model == ACPI_IRQ_MODEL_IOAPIC) {
        status = uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC);
        if (status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND)
            pr_warn("ACPI: _PIC failed (%s)\n", uacpi_status_to_string(status));
    }
    acpi_ec_install();
    status = uacpi_namespace_initialize();
    if (status != UACPI_STATUS_OK) {
        pr_warn("ACPI: namespace initialization failed (%s)\n", uacpi_status_to_string(status));
        return -ENODEV;
    }
    acpi_namespace_loaded = true;
    if (acpi_bus_scan(uacpi_namespace_root()))
        pr_warn("ACPI: failed to enumerate one or more namespace devices\n");
    status = uacpi_finalize_gpe_initialization();
    if (status != UACPI_STATUS_OK)
        pr_warn("ACPI: GPE initialization failed (%s)\n", uacpi_status_to_string(status));
    return 0;
}
arch_initcall(acpi_init);

static int __init acpi_scan_init(void)
{
    if (acpi_bus_initialized()) acpi_default_enumeration();
    return 0;
}
subsys_initcall_sync(acpi_scan_init);

static const struct acpi_device_id *acpi_match_id(const struct acpi_device_id *ids,
                                                struct acpi_device *adev)
{
    if (!ids || !acpi_device_is_present(adev)) return NULL;
    struct acpi_hardware_id *hwid;
    list_for_each_entry(hwid, &adev->pnp.ids, list) {
        for (const struct acpi_device_id *id = ids; id->id[0] || id->cls; ++id) {
            if (id->id[0] && !strcmp(hwid->id, (const char *)id->id)) return id;
            if (!id->cls || strlen(hwid->id) != 6) continue;
            u32 cls = 0;
            unsigned int i;
            for (i = 0; i < 6; ++i) {
                char c = hwid->id[i];
                if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
                if (c >= 'A' && c <= 'F') cls = cls * 16 + c - 'A' + 10;
                else if (c >= '0' && c <= '9') cls = cls * 16 + c - '0';
                else break;
            }
            if (i == 6 && !((cls ^ id->cls) & id->cls_msk)) return id;
        }
    }
    return NULL;
}

/** @brief Match a device's hardware and compatible identifiers. */
int acpi_match_device_ids(struct acpi_device *adev, const struct acpi_device_id *ids)
{
    return acpi_match_id(ids, adev) ? 0 : -ENOENT;
}
EXPORT_SYMBOL(acpi_match_device_ids);

const struct acpi_device_id *acpi_match_device(const struct acpi_device_id *ids,
                                               const struct device *dev)
{
    return acpi_match_id(ids, ACPI_COMPANION(dev));
}
EXPORT_SYMBOL_GPL(acpi_match_device);

const void *acpi_device_get_match_data(const struct device *dev)
{
    if (!dev->driver) return NULL;
    const struct acpi_device_id *id = acpi_match_device(dev->driver->acpi_match_table, dev);
    return id ? (const void *)id->driver_data : NULL;
}
EXPORT_SYMBOL_GPL(acpi_device_get_match_data);

static int acpi_device_match(struct device *dev, const struct device_driver *driver)
{
    struct acpi_device *adev = to_acpi_device(dev);
    return adev->flags.match_driver && acpi_match_id(driver->acpi_match_table, adev);
}

static uacpi_status acpi_notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 event)
{
    (void)node;
    struct acpi_device *adev = context;
    struct acpi_driver *driver = to_acpi_driver(adev->dev.driver);
    if (event >= 0x80 || (driver->flags & ACPI_DRIVER_ALL_NOTIFY_EVENTS))
        driver->ops.notify(adev, event);
    return UACPI_STATUS_OK;
}

static int acpi_device_probe(struct device *dev)
{
    struct acpi_device *adev = to_acpi_device(dev);
    struct acpi_driver *driver = to_acpi_driver(dev->driver);
    if (!driver->ops.add) return -ENOSYS;
    int rc = driver->ops.add(adev);
    if (rc) return rc;
    if (driver->ops.notify &&
        uacpi_install_notify_handler(adev->handle, acpi_notify, adev) != UACPI_STATUS_OK) {
        if (driver->ops.remove) driver->ops.remove(adev);
        adev->driver_data = NULL;
        return -ENODEV;
    }
    acpi_device_set_enumerated(adev);
    return 0;
}

static void acpi_device_remove(struct device *dev)
{
    struct acpi_device *adev = to_acpi_device(dev);
    struct acpi_driver *driver = to_acpi_driver(dev->driver);
    if (driver->ops.notify) uacpi_uninstall_notify_handler(adev->handle, acpi_notify);
    if (driver->ops.remove) driver->ops.remove(adev);
    adev->driver_data = NULL;
    if (!adev->physical_node_count) acpi_device_clear_enumerated(adev);
}

void acpi_set_modalias(struct acpi_device *adev, const char *default_id, char *modalias, size_t len)
{
    const char *compatible;
    if (adev && !strcmp(acpi_device_hid(adev), "PRP0001") &&
        !fwnode_property_read_string(acpi_fwnode_handle(adev), "compatible", &compatible)) {
        const char *comma = strchr(compatible, ',');
        default_id = comma ? comma + 1 : compatible;
    }
    strscpy(modalias, default_id, len);
}
EXPORT_SYMBOL_GPL(acpi_set_modalias);

static int acpi_modalias(struct acpi_device *adev, char *buf, size_t size)
{
    if (list_empty(&adev->pnp.ids)) return -ENODEV;
    int len = scnprintf(buf, size, "acpi:");
    struct acpi_hardware_id *id;
    list_for_each_entry(id, &adev->pnp.ids, list)
        len += scnprintf(buf + len, size - len, "%s:", id->id);
    return len;
}

/** @brief Format the ACPI modalias of a device with a firmware companion. */
int acpi_device_modalias(struct device *dev, char *buf, int size)
{
    struct acpi_device *adev = ACPI_COMPANION(dev);
    if (!adev) return -ENODEV;
    if (size < 2) return -EINVAL;
    int len = acpi_modalias(adev, buf, size - 1);
    if (len < 0) return len;
    buf[len++] = '\n';
    buf[len] = 0;
    return len;
}
EXPORT_SYMBOL_GPL(acpi_device_modalias);

int acpi_device_uevent_modalias(const struct device *dev, struct kobj_uevent_env *env)
{
    struct acpi_device *adev = ACPI_COMPANION(dev);
    if (!adev) return -ENODEV;
    char alias[512];
    int len = acpi_modalias(adev, alias, sizeof(alias));
    return len < 0 ? len : add_uevent_var(env, "MODALIAS=%s", alias);
}
EXPORT_SYMBOL_GPL(acpi_device_uevent_modalias);

static int acpi_device_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    struct acpi_device *adev = to_acpi_device((struct device *)dev);
    char alias[512];
    if (acpi_modalias(adev, alias, sizeof(alias)) < 0) return 0;
    return add_uevent_var(env, "MODALIAS=%s", alias);
}

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    int len = acpi_modalias(to_acpi_device(dev), buf, PAGE_SIZE - 1);
    return len < 0 ? len : len + sysfs_emit_at(buf, len, "\n");
}
static DEVICE_ATTR_RO(modalias);

static ssize_t hid_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%s\n", acpi_device_hid(to_acpi_device(dev)));
}
static DEVICE_ATTR_RO(hid);

static ssize_t uid_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%s\n", acpi_device_uid(to_acpi_device(dev)));
}
static DEVICE_ATTR_RO(uid);

static ssize_t path_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    const char *path = uacpi_namespace_node_generate_absolute_path(to_acpi_device(dev)->handle);
    if (!path) return -ENOMEM;
    int len = sysfs_emit(buf, "%s\n", path);
    uacpi_free_absolute_path(path);
    return len;
}
static DEVICE_ATTR_RO(path);

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct acpi_device *adev = to_acpi_device(dev);
    u32 status;
    if (acpi_bus_get_status(adev)) return -EIO;
    memcpy(&status, &adev->status, sizeof(status));
    return sysfs_emit(buf, "%u\n", status);
}
static DEVICE_ATTR_RO(status);

static ssize_t adr_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "0x%08llx\n", (unsigned long long)acpi_device_adr(to_acpi_device(dev)));
}
static DEVICE_ATTR_RO(adr);

static umode_t acpi_attr_visible(struct kobject *kobj, struct attribute *attr, int index)
{
    (void)index;
    struct acpi_device *adev = to_acpi_device(kobj_to_dev(kobj));
    if (attr == &dev_attr_adr.attr && !adev->pnp.type.bus_address) return 0;
    if (attr == &dev_attr_uid.attr && !acpi_device_uid(adev)) return 0;
    if ((attr == &dev_attr_hid.attr || attr == &dev_attr_modalias.attr) &&
        list_empty(&adev->pnp.ids)) return 0;
    return attr->mode;
}
static struct attribute *acpi_attrs[] = {
    &dev_attr_hid.attr, &dev_attr_uid.attr, &dev_attr_path.attr,
    &dev_attr_status.attr, &dev_attr_adr.attr, &dev_attr_modalias.attr, NULL
};
static const struct attribute_group acpi_group = {
    .attrs = acpi_attrs, .is_visible = acpi_attr_visible,
};
static const struct attribute_group *acpi_groups[] = { &acpi_group, NULL };

const struct bus_type acpi_bus_type = {
    .name = "acpi",
    .match = acpi_device_match,
    .probe = acpi_device_probe,
    .remove = acpi_device_remove,
    .uevent = acpi_device_uevent,
    .dev_groups = acpi_groups,
};
EXPORT_SYMBOL_GPL(acpi_bus_type);

int __acpi_bus_register_driver(struct acpi_driver *driver, struct module *owner)
{
    driver->drv.name = driver->name;
    driver->drv.bus = &acpi_bus_type;
    driver->drv.owner = owner;
    driver->drv.acpi_match_table = driver->ids;
    return driver_register(&driver->drv);
}
EXPORT_SYMBOL(__acpi_bus_register_driver);

void acpi_bus_unregister_driver(struct acpi_driver *driver)
{
    driver_unregister(&driver->drv);
}
EXPORT_SYMBOL(acpi_bus_unregister_driver);

static void acpi_bus_private_data_handler(acpi_handle handle, void *data)
{
    (void)handle;
    (void)data;
}

int acpi_bus_attach_private_data(acpi_handle handle, void *data)
{
    return ACPI_SUCCESS(acpi_attach_data(handle, acpi_bus_private_data_handler, data)) ? 0 : -ENODEV;
}
EXPORT_SYMBOL_GPL(acpi_bus_attach_private_data);

int acpi_bus_get_private_data(acpi_handle handle, void **data)
{
    if (!data) return -EINVAL;
    return ACPI_SUCCESS(acpi_get_data(handle, acpi_bus_private_data_handler, data)) ? 0 : -ENODEV;
}
EXPORT_SYMBOL_GPL(acpi_bus_get_private_data);

void acpi_bus_detach_private_data(acpi_handle handle)
{
    acpi_detach_data(handle, acpi_bus_private_data_handler);
}
EXPORT_SYMBOL_GPL(acpi_bus_detach_private_data);
