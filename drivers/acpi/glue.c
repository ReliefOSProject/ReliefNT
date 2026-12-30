/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/slab.h>
#include <linux/sprintf.h>

static void physical_node_name(char *name, size_t size, unsigned int id)
{
    if (id) snprintf(name, size, "physical_node%u", id);
    else snprintf(name, size, "physical_node");
}

/** @brief Associate a physical device with its firmware companion and publish both links. */
int acpi_bind_one(struct device *dev, struct acpi_device *adev)
{
    struct acpi_device *old = ACPI_COMPANION(dev);
    if (old && adev && old != adev) return -EINVAL;
    if (!adev) adev = old;
    if (!adev || &adev->dev == dev) return -ENODEV;
    struct acpi_device_physical_node *node = kzalloc(sizeof(*node), GFP_KERNEL);
    if (!node) return -ENOMEM;
    mutex_lock(&adev->physical_node_lock);
    struct acpi_device_physical_node *entry;
    struct list_head *at = &adev->physical_node_list;
    list_for_each_entry(entry, &adev->physical_node_list, node) {
        if (entry->dev == dev) {
            mutex_unlock(&adev->physical_node_lock);
            kfree(node);
            return 0;
        }
        if (entry->node_id == node->node_id) {
            ++node->node_id;
            at = &entry->node;
        }
    }
    char name[32];
    physical_node_name(name, sizeof(name), node->node_id);
    int rc = sysfs_create_link(&adev->dev.kobj, &dev->kobj, name);
    if (!rc) {
        rc = sysfs_create_link(&dev->kobj, &adev->dev.kobj, "firmware_node");
        if (rc) sysfs_remove_link(&adev->dev.kobj, name);
    }
    if (!rc) {
        if (!old) ACPI_COMPANION_SET(dev, adev);
        acpi_dev_get(adev);
        node->dev = get_device(dev);
        list_add(&node->node, at);
        ++adev->physical_node_count;
        acpi_device_set_enumerated(adev);
        if (!adev->fwnode.dev) adev->fwnode.dev = dev;
    }
    mutex_unlock(&adev->physical_node_lock);
    if (rc) kfree(node);
    return rc;
}
EXPORT_SYMBOL_GPL(acpi_bind_one);

int acpi_unbind_one(struct device *dev)
{
    struct acpi_device *adev = ACPI_COMPANION(dev);
    if (!adev || &adev->dev == dev) return 0;
    mutex_lock(&adev->physical_node_lock);
    struct acpi_device_physical_node *node;
    list_for_each_entry(node, &adev->physical_node_list, node) {
        if (node->dev != dev) continue;
        char name[32];
        physical_node_name(name, sizeof(name), node->node_id);
        list_del(&node->node);
        if (!--adev->physical_node_count && !adev->dev.driver)
            acpi_device_clear_enumerated(adev);
        sysfs_remove_link(&dev->kobj, "firmware_node");
        sysfs_remove_link(&adev->dev.kobj, name);
        if (adev->fwnode.dev == dev) {
            struct acpi_device_physical_node *first = list_first_entry_or_null(
                &adev->physical_node_list, struct acpi_device_physical_node, node);
            adev->fwnode.dev = first ? first->dev : NULL;
        }
        set_primary_fwnode(dev, NULL);
        mutex_unlock(&adev->physical_node_lock);
        kfree(node);
        put_device(dev);
        acpi_dev_put(adev);
        return 0;
    }
    mutex_unlock(&adev->physical_node_lock);
    return 0;
}
EXPORT_SYMBOL_GPL(acpi_unbind_one);

struct device *acpi_get_first_physical_node(struct acpi_device *adev)
{
    if (!adev) return NULL;
    mutex_lock(&adev->physical_node_lock);
    struct acpi_device_physical_node *node = list_first_entry_or_null(&adev->physical_node_list,
                                                    struct acpi_device_physical_node, node);
    struct device *dev = node ? node->dev : NULL;
    mutex_unlock(&adev->physical_node_lock);
    return dev;
}
EXPORT_SYMBOL_GPL(acpi_get_first_physical_node);
