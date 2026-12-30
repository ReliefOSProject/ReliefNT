/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/string.h>
#include "pci.h"
#include <linux/kstrtox.h>
#include <linux/bitops.h>
#include <linux/pm_runtime.h>

#define PCI_ID_ATTR(member, format)                                           \
    static ssize_t member##_show(struct device *dev,                          \
                                   struct device_attribute *attr, char *buf)    \
    {                                                                         \
        (void)attr;                                                           \
        return sysfs_emit(buf, format "\n", to_pci_dev(dev)->member);          \
    }                                                                         \
    static DEVICE_ATTR_RO(member)

PCI_ID_ATTR(vendor, "0x%04x");
PCI_ID_ATTR(device, "0x%04x");
PCI_ID_ATTR(subsystem_vendor, "0x%04x");
PCI_ID_ATTR(subsystem_device, "0x%04x");
PCI_ID_ATTR(class, "0x%06x");
PCI_ID_ATTR(revision, "0x%02x");
PCI_ID_ATTR(irq, "%u");

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    const struct pci_dev *pdev = to_pci_dev(dev);
    return sysfs_emit(buf, "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X\n",
                      pdev->vendor, pdev->device, pdev->subsystem_vendor, pdev->subsystem_device,
                      pdev->class >> 16, (pdev->class >> 8) & 255, pdev->class & 255);
}
static DEVICE_ATTR_RO(modalias);

static ssize_t enable_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%d\n", atomic_read(&to_pci_dev(dev)->enable_cnt));
}
static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
                            const char *buf, size_t count)
{
    (void)attr;
    if (!capable(CAP_SYS_ADMIN)) return -EPERM;
    unsigned long val;
    if (kstrtoul(buf, 0, &val)) return -EINVAL;
    struct pci_dev *pdev = to_pci_dev(dev);
    device_lock(dev);
    int rc = 0;
    if (dev->driver) rc = -EBUSY;
    else if (val) rc = pci_enable_device(pdev);
    else if (pci_is_enabled(pdev)) pci_disable_device(pdev);
    else rc = -EIO;
    device_unlock(dev);
    return rc ? rc : (ssize_t)count;
}
static DEVICE_ATTR_RW(enable);

static ssize_t resource_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct pci_dev *pdev = to_pci_dev(dev);
    int count = pdev->subordinate ? DEVICE_COUNT_RESOURCE : PCI_BRIDGE_RESOURCES;
    int n = 0;
    for (int i = 0; i < count; ++i) {
        struct resource *res = pci_resource_n(pdev, i);
        n += sysfs_emit_at(buf, n, "0x%016llx 0x%016llx 0x%016llx\n",
                           (unsigned long long)res->start, (unsigned long long)res->end,
                           (unsigned long long)res->flags);
    }
    return n;
}
static DEVICE_ATTR_RO(resource);

static ssize_t driver_override_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    device_lock(dev);
    const char *override = to_pci_dev(dev)->driver_override;
    int len = sysfs_emit(buf, "%s\n", override ? override : "(null)");
    device_unlock(dev);
    return len;
}

static ssize_t driver_override_store(struct device *dev, struct device_attribute *attr,
                                     const char *buf, size_t count)
{
    (void)attr;
    int rc = driver_set_override(dev, &to_pci_dev(dev)->driver_override, buf, count);
    return rc ? rc : (ssize_t)count;
}
static DEVICE_ATTR_RW(driver_override);

static ssize_t rescan_store(const struct bus_type *bus, const char *buf, size_t count)
{
    (void)bus;
    unsigned long val;
    if (kstrtoul(buf, 0, &val)) return -EINVAL;
    if (val) {
        pci_lock_rescan_remove();
        struct pci_bus *root = NULL;
        while ((root = pci_find_next_bus(root))) pci_rescan_bus(root);
        pci_unlock_rescan_remove();
    }
    return count;
}
static BUS_ATTR_WO(rescan);
static struct attribute *pci_bus_attrs[] = { &bus_attr_rescan.attr, NULL };
static const struct attribute_group pci_bus_group = { .attrs = pci_bus_attrs };
const struct attribute_group *pci_bus_groups[] = { &pci_bus_group, NULL };

static ssize_t dev_rescan_store(struct device *dev, struct device_attribute *attr,
                                const char *buf, size_t count)
{
    (void)attr;
    unsigned long val;
    if (kstrtoul(buf, 0, &val)) return -EINVAL;
    if (val) {
        struct pci_bus *bus = dev_is_pci(dev) ? to_pci_dev(dev)->bus : to_pci_bus(dev);
        pci_lock_rescan_remove();
        pci_rescan_bus(bus);
        pci_unlock_rescan_remove();
    }
    return count;
}
static DEVICE_ATTR(rescan, 0200, NULL, dev_rescan_store);
static struct attribute *pcibus_attrs[] = { &dev_attr_rescan.attr, NULL };
ATTRIBUTE_GROUPS(pcibus);
const struct class pcibus_class = { .name = "pci_bus", .dev_groups = pcibus_groups };

static ssize_t remove_store(struct device *dev, struct device_attribute *attr,
                             const char *buf, size_t count)
{
    unsigned long val;
    if (kstrtoul(buf, 0, &val)) return -EINVAL;
    if (val && device_remove_file_self(dev, attr))
        pci_stop_and_remove_bus_device_locked(to_pci_dev(dev));
    return count;
}
static DEVICE_ATTR(remove, 0220, NULL, remove_store);

static ssize_t dma_mask_bits_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%d\n", fls64(*dev->dma_mask));
}
static DEVICE_ATTR_RO(dma_mask_bits);

static ssize_t consistent_dma_mask_bits_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%d\n", fls64(dev->coherent_dma_mask));
}
static DEVICE_ATTR_RO(consistent_dma_mask_bits);

static ssize_t secondary_bus_number_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    u8 n;
    if (pci_user_read_config_byte(to_pci_dev(dev), PCI_SECONDARY_BUS, &n)) return -EIO;
    return sysfs_emit(buf, "%u\n", n);
}
static DEVICE_ATTR_RO(secondary_bus_number);

static ssize_t subordinate_bus_number_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    u8 n;
    if (pci_user_read_config_byte(to_pci_dev(dev), PCI_SUBORDINATE_BUS, &n)) return -EIO;
    return sysfs_emit(buf, "%u\n", n);
}
static DEVICE_ATTR_RO(subordinate_bus_number);

static ssize_t power_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%s\n", pci_power_name(to_pci_dev(dev)->current_state));
}
static DEVICE_ATTR_RO(power_state);

#if defined(CONFIG_PM) && defined(CONFIG_ACPI)
static ssize_t d3cold_allowed_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "%u\n", to_pci_dev(dev)->d3cold_allowed);
}

static ssize_t d3cold_allowed_store(struct device *dev, struct device_attribute *attr,
                                    const char *buf, size_t count)
{
    (void)attr;
    unsigned long allowed;
    if (kstrtoul(buf, 0, &allowed)) return -EINVAL;
    struct pci_dev *pdev = to_pci_dev(dev);
    pdev->d3cold_allowed = !!allowed;
    pci_bridge_d3_update(pdev);
    pm_runtime_resume(dev);
    return count;
}
static DEVICE_ATTR_RW(d3cold_allowed);
#endif

static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
                           const char *buf, size_t count)
{
    unsigned long value;
    (void)attr;
    if (kstrtoul(buf, 0, &value) || value != 1) return -EINVAL;
    pm_runtime_get_sync(dev);
    int ret = pci_reset_function(to_pci_dev(dev));
    pm_runtime_put(dev);
    return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(reset);

static umode_t pci_dev_attr_is_visible(struct kobject *obj, struct attribute *attr, int n)
{
    (void)n;
    if ((attr == &dev_attr_reset.attr || attr == &dev_attr_reset_method.attr) &&
        !pci_reset_supported(to_pci_dev(kobj_to_dev(obj)))) return 0;
    if ((attr == &dev_attr_secondary_bus_number.attr || attr == &dev_attr_subordinate_bus_number.attr) &&
        !pci_is_bridge(to_pci_dev(kobj_to_dev(obj)))) return 0;
    return attr->mode;
}

/* Restrict unprivileged reads to the public header. A partial read must not
 * touch registers outside the requested range, including read-clear status. */
static ssize_t config_read(struct file *file, struct kobject *obj, struct bin_attribute *attr,
                           char *buf, loff_t pos, size_t count)
{
    (void)file;
    struct pci_dev *pdev = to_pci_dev(kobj_to_dev(obj));
    (void)attr;
    size_t limit = pdev->cfg_size;
    if (!capable(CAP_SYS_ADMIN))
        limit = pdev->hdr_type == PCI_HEADER_TYPE_CARDBUS ? 128 : 64;
    if (pos < 0)
        return -EINVAL;
    if ((size_t)pos >= limit)
        return 0;
    if (count > limit - (size_t)pos)
        count = limit - (size_t)pos;
    pci_config_pm_runtime_get(pdev);
    size_t i = 0;
    while (i < count) {
        int where = pos + i;
        if (!(where & 3) && count - i >= 4) {
            u32 v;
            if (pci_user_read_config_dword(pdev, where, &v))
                v = ~0U;
            memcpy(buf + i, &v, sizeof(v));
            i += sizeof(v);
        } else if (!(where & 1) && count - i >= 2) {
            u16 v;
            if (pci_user_read_config_word(pdev, where, &v))
                v = 0xffff;
            memcpy(buf + i, &v, sizeof(v));
            i += sizeof(v);
        } else {
            u8 v;
            if (pci_user_read_config_byte(pdev, where, &v))
                v = 0xff;
            buf[i++] = v;
        }
    }
    pci_config_pm_runtime_put(pdev);
    return i;
}
static ssize_t config_write(struct file *file, struct kobject *obj, struct bin_attribute *attr,
                            char *buf, loff_t pos, size_t count)
{
    (void)file;
    (void)attr;
    struct pci_dev *dev = to_pci_dev(kobj_to_dev(obj));
    if (pos < 0 || pos >= dev->cfg_size) return -EFBIG;
    if (count > (size_t)(dev->cfg_size - pos)) count = dev->cfg_size - pos;
    pci_config_pm_runtime_get(dev);
    size_t i = 0;
    while (i < count) {
        int where = pos + i;
        if (!(where & 3) && count - i >= 4) {
            u32 value;
            memcpy(&value, buf + i, 4);
            if (pci_user_write_config_dword(dev, where, value)) goto fail;
            i += 4;
        } else if (!(where & 1) && count - i >= 2) {
            u16 value;
            memcpy(&value, buf + i, 2);
            if (pci_user_write_config_word(dev, where, value)) goto fail;
            i += 2;
        } else {
            if (pci_user_write_config_byte(dev, where, buf[i])) goto fail;
            ++i;
        }
    }
    pci_config_pm_runtime_put(dev);
    return i;
fail:
    pci_config_pm_runtime_put(dev);
    return i ? (ssize_t)i : -EIO;
}
static BIN_ATTR(config, 0644, config_read, config_write, PCI_CFG_SPACE_SIZE);
static struct bin_attribute bin_attr_config_ext =
    __BIN_ATTR(config, 0644, config_read, config_write, PCI_CFG_SPACE_EXP_SIZE);
static umode_t pci_bin_attr_is_visible(struct kobject *obj, struct bin_attribute *attr, int n)
{
    (void)n;
    return attr->size == (size_t)to_pci_dev(kobj_to_dev(obj))->cfg_size ? attr->attr.mode : 0;
}

static struct attribute *pci_dev_attrs[] = {
    &dev_attr_power_state.attr, &dev_attr_reset.attr, &dev_attr_reset_method.attr,
#if defined(CONFIG_PM) && defined(CONFIG_ACPI)
    &dev_attr_d3cold_allowed.attr,
#endif
    &dev_attr_vendor.attr, &dev_attr_device.attr, &dev_attr_class.attr, &dev_attr_revision.attr,
    &dev_attr_subsystem_vendor.attr, &dev_attr_subsystem_device.attr, &dev_attr_modalias.attr,
    &dev_attr_irq.attr, &dev_attr_enable.attr, &dev_attr_resource.attr,
    &dev_attr_driver_override.attr, &dev_attr_remove.attr, &dev_attr_rescan.attr,
    &dev_attr_dma_mask_bits.attr, &dev_attr_consistent_dma_mask_bits.attr,
    &dev_attr_secondary_bus_number.attr, &dev_attr_subordinate_bus_number.attr, NULL,
};
static struct bin_attribute *pci_dev_bin_attrs[] = { &bin_attr_config, &bin_attr_config_ext, NULL };
static const struct attribute_group pci_dev_group = {
    .is_visible = pci_dev_attr_is_visible, .is_bin_visible = pci_bin_attr_is_visible,
    .attrs = pci_dev_attrs, .bin_attrs = pci_dev_bin_attrs,
};
const struct attribute_group *pci_dev_groups[] = { &pci_dev_group, NULL };
