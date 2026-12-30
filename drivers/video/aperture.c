/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/aperture.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

struct aperture_range {
    struct list_head list;
    struct platform_device *pdev;
    resource_size_t first, last;
};

static DEFINE_MUTEX(aperture_lock);
static LIST_HEAD(apertures);

static void release_aperture(void *data)
{
    struct aperture_range *range = data;
    mutex_lock(&aperture_lock);
    list_del_init(&range->list);
    mutex_unlock(&aperture_lock);
}

/** @brief Register a firmware display until its platform device is detached. */
int devm_aperture_acquire_for_platform_device(struct platform_device *pdev,
                                               resource_size_t base, resource_size_t size)
{
    if (!size || size - 1 > (resource_size_t)-1 - base) return -EINVAL;
    struct aperture_range *range = devm_kzalloc(&pdev->dev, sizeof(*range), GFP_KERNEL);
    if (!range) return -ENOMEM;
    range->pdev = pdev;
    range->first = base;
    range->last = base + (size - 1);
    struct aperture_range *other;
    mutex_lock(&aperture_lock);
    list_for_each_entry(other, &apertures, list) {
        if (base <= other->last && range->last >= other->first) {
            mutex_unlock(&aperture_lock);
            return -EBUSY;
        }
    }
    list_add_tail(&range->list, &apertures);
    mutex_unlock(&aperture_lock);
    return devm_add_action_or_reset(&pdev->dev, release_aperture, range);
}
EXPORT_SYMBOL(devm_aperture_acquire_for_platform_device);

/** @brief Drop all overlapping firmware owners before binding the native driver. */
int aperture_remove_conflicting_devices(resource_size_t base, resource_size_t size,
                                        const char *name)
{
    (void)name;
    if (!size || size - 1 > (resource_size_t)-1 - base) return -EINVAL;
    for (;;) {
        struct aperture_range *range;
        struct platform_device *victim = NULL;
        mutex_lock(&aperture_lock);
        list_for_each_entry(range, &apertures, list) {
            if (base > range->last || base + (size - 1) < range->first) continue;
            victim = range->pdev;
            get_device(&victim->dev);
            list_del_init(&range->list);
            break;
        }
        mutex_unlock(&aperture_lock);
        if (!victim) return 0;
        platform_device_unregister(victim);
        put_device(&victim->dev);
    }
}
EXPORT_SYMBOL(aperture_remove_conflicting_devices);

int aperture_remove_conflicting_pci_devices(struct pci_dev *pdev, const char *name)
{
    for (int i = 0; i < PCI_STD_NUM_BARS; ++i) {
        if (!(pci_resource_flags(pdev, i) & IORESOURCE_MEM) || !pci_resource_len(pdev, i))
            continue;
        int rc = aperture_remove_conflicting_devices(pci_resource_start(pdev, i),
                                                      pci_resource_len(pdev, i), name);
        if (rc) return rc;
    }
    return 0;
}
EXPORT_SYMBOL(aperture_remove_conflicting_pci_devices);
