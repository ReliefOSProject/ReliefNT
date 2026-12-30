/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/virtio_config.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/printk.h>

static DEFINE_IDA(virtio_index_ida);

static ssize_t device_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "0x%04x\n", dev_to_virtio(dev)->id.device);
}
static DEVICE_ATTR_RO(device);

static ssize_t vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    return sysfs_emit(buf, "0x%04x\n", dev_to_virtio(dev)->id.vendor);
}
static DEVICE_ATTR_RO(vendor);

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct virtio_device *vdev = dev_to_virtio(dev);
    return sysfs_emit(buf, "0x%08x\n", vdev->config->get_status(vdev));
}
static DEVICE_ATTR_RO(status);

static ssize_t modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    const struct virtio_device_id *id = &dev_to_virtio(dev)->id;
    return sysfs_emit(buf, "virtio:d%08Xv%08X\n", id->device, id->vendor);
}
static DEVICE_ATTR_RO(modalias);

static ssize_t features_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    u64 features = READ_ONCE(dev_to_virtio(dev)->features);
    for (unsigned int i = 0; i < 64; ++i)
        buf[i] = (features & BIT_ULL(i)) ? '1' : '0';
    buf[64] = '\n';
    buf[65] = '\0';
    return 65;
}
static DEVICE_ATTR_RO(features);

static struct attribute *virtio_dev_attrs[] = {
    &dev_attr_device.attr, &dev_attr_vendor.attr, &dev_attr_status.attr,
    &dev_attr_modalias.attr, &dev_attr_features.attr, NULL
};
ATTRIBUTE_GROUPS(virtio_dev);

static int virtio_dev_match(struct device *dev, const struct device_driver *driver)
{
    const struct virtio_device_id *want = drv_to_virtio(driver)->id_table;
    const struct virtio_device_id *have = &dev_to_virtio(dev)->id;

    for (; want->device; ++want) {
        if (want->device != VIRTIO_DEV_ANY_ID && want->device != have->device)
            continue;
        if (want->vendor == VIRTIO_DEV_ANY_ID || want->vendor == have->vendor)
            return 1;
    }
    return 0;
}

static u64 feature_mask(const unsigned int *table, unsigned int count)
{
    u64 bits = 0;
    for (unsigned int i = 0; i < count; ++i)
        bits |= BIT_ULL(table[i]);
    return bits;
}

void virtio_check_driver_offered_feature(const struct virtio_device *dev, unsigned int bit)
{
    if (!dev->dev.driver)
        return;
    const struct virtio_driver *drv = drv_to_virtio(dev->dev.driver);
    for (unsigned int i = 0; i < drv->feature_table_size; ++i)
        if (drv->feature_table[i] == bit)
            return;
    for (unsigned int i = 0; i < drv->feature_table_size_legacy; ++i)
        if (drv->feature_table_legacy[i] == bit)
            return;
    pr_warn("%s: driver %s checked undeclared feature %u\n", dev_name(&dev->dev),
            drv->driver.name, bit);
}
EXPORT_SYMBOL_GPL(virtio_check_driver_offered_feature);

/* Both gates are protected by config_lock. Coalesce events until both open. */
static void dispatch_change(struct virtio_device *dev)
{
    if (!dev->config_change_pending || !dev->config_core_enabled ||
        dev->config_driver_disabled || !dev->dev.driver)
        return;
    struct virtio_driver *drv = drv_to_virtio(dev->dev.driver);
    dev->config_change_pending = false;
    if (drv->config_changed)
        drv->config_changed(dev);
}

void virtio_config_changed(struct virtio_device *dev)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->config_lock, flags);
    dev->config_change_pending = true;
    dispatch_change(dev);
    spin_unlock_irqrestore(&dev->config_lock, flags);
}
EXPORT_SYMBOL_GPL(virtio_config_changed);

static void config_gate(struct virtio_device *dev, bool *gate, bool value)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->config_lock, flags);
    *gate = value;
    dispatch_change(dev);
    spin_unlock_irqrestore(&dev->config_lock, flags);
}

void virtio_config_driver_disable(struct virtio_device *dev)
{
    config_gate(dev, &dev->config_driver_disabled, true);
}
EXPORT_SYMBOL_GPL(virtio_config_driver_disable);

void virtio_config_driver_enable(struct virtio_device *dev)
{
    config_gate(dev, &dev->config_driver_disabled, false);
}
EXPORT_SYMBOL_GPL(virtio_config_driver_enable);

void virtio_add_status(struct virtio_device *dev, unsigned int status)
{
    dev->config->set_status(dev, dev->config->get_status(dev) | status);
}
EXPORT_SYMBOL_GPL(virtio_add_status);

void virtio_reset_device(struct virtio_device *dev)
{
    dev->config->reset(dev);
}
EXPORT_SYMBOL_GPL(virtio_reset_device);

static int virtio_features_ok(struct virtio_device *dev)
{
    if (!virtio_has_feature(dev, VIRTIO_F_VERSION_1))
        return 0;
    virtio_add_status(dev, VIRTIO_CONFIG_S_FEATURES_OK);
    return dev->config->get_status(dev) & VIRTIO_CONFIG_S_FEATURES_OK ? 0 : -ENODEV;
}

static int negotiate(struct virtio_device *dev, struct virtio_driver *drv)
{
    u64 offered = dev->config->get_features(dev);
    u64 allowed;
    if (!(offered & BIT_ULL(VIRTIO_F_VERSION_1)) && drv->feature_table_legacy)
        allowed = feature_mask(drv->feature_table_legacy, drv->feature_table_size_legacy);
    else
        allowed = feature_mask(drv->feature_table, drv->feature_table_size);

    for (unsigned int i = VIRTIO_TRANSPORT_F_START; i < VIRTIO_TRANSPORT_F_END; ++i)
        allowed |= BIT_ULL(i);
    dev->features = offered & allowed;
    int ret = dev->config->finalize_features(dev);
    if (!ret && drv->validate) {
        u64 before = dev->features;
        ret = drv->validate(dev);
        if (!ret && dev->features != before)
            ret = dev->config->finalize_features(dev);
    }
    return ret ? ret : virtio_features_ok(dev);
}

static int virtio_dev_probe(struct device *dev)
{
    struct virtio_device *vdev = dev_to_virtio(dev);
    struct virtio_driver *drv = drv_to_virtio(dev->driver);
    virtio_add_status(vdev, VIRTIO_CONFIG_S_DRIVER);
    int ret = negotiate(vdev, drv);
    if (!ret)
        ret = drv->probe(vdev);
    if (ret) {
        virtio_add_status(vdev, VIRTIO_CONFIG_S_FAILED);
        return ret;
    }
    if (!(vdev->config->get_status(vdev) & VIRTIO_CONFIG_S_DRIVER_OK))
        virtio_device_ready(vdev);
    if (drv->scan)
        drv->scan(vdev);
    config_gate(vdev, &vdev->config_core_enabled, true);
    return 0;
}

static void virtio_dev_remove(struct device *dev)
{
    struct virtio_device *vdev = dev_to_virtio(dev);
    config_gate(vdev, &vdev->config_core_enabled, false);
    drv_to_virtio(dev->driver)->remove(vdev);
    if (vdev->config->get_status(vdev))
        pr_warn("%s: device still active after remove\n", dev_name(dev));
    virtio_add_status(vdev, VIRTIO_CONFIG_S_ACKNOWLEDGE);
}

static int virtio_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    const struct virtio_device_id *id = &dev_to_virtio(dev)->id;
    return add_uevent_var(env, "MODALIAS=virtio:d%08Xv%08X", id->device, id->vendor);
}

static const struct bus_type virtio_bus = {
    .uevent = virtio_uevent,
    .name = "virtio",
    .dev_groups = virtio_dev_groups,
    .match = virtio_dev_match,
    .probe = virtio_dev_probe,
    .remove = virtio_dev_remove,
};

int __register_virtio_driver(struct virtio_driver *drv, struct module *owner)
{
    if (!drv->id_table || !drv->probe || !drv->remove ||
        (drv->feature_table_size && !drv->feature_table) ||
        (drv->feature_table_size_legacy && !drv->feature_table_legacy))
        return -EINVAL;
    for (unsigned int i = 0; i < drv->feature_table_size; ++i)
        if (drv->feature_table[i] >= 64)
            return -EINVAL;
    for (unsigned int i = 0; i < drv->feature_table_size_legacy; ++i)
        if (drv->feature_table_legacy[i] >= 64)
            return -EINVAL;
    drv->driver.bus = &virtio_bus;
    drv->driver.owner = owner;
    return driver_register(&drv->driver);
}
EXPORT_SYMBOL_GPL(__register_virtio_driver);

void unregister_virtio_driver(struct virtio_driver *drv)
{
    driver_unregister(&drv->driver);
}
EXPORT_SYMBOL_GPL(unregister_virtio_driver);

bool is_virtio_device(struct device *dev)
{
    return dev->bus == &virtio_bus;
}
EXPORT_SYMBOL_GPL(is_virtio_device);

int register_virtio_device(struct virtio_device *dev)
{
    dev->dev.bus = &virtio_bus;
    device_initialize(&dev->dev);
    spin_lock_init(&dev->config_lock);
    spin_lock_init(&dev->vqs_list_lock);
    INIT_LIST_HEAD(&dev->vqs);
    dev->config_core_enabled = false;
    dev->config_change_pending = false;
    dev->config_driver_disabled = false;

    int ret = ida_alloc(&virtio_index_ida, GFP_KERNEL);
    if (ret < 0)
        goto failed;
    dev->index = ret;
    ret = dev_set_name(&dev->dev, "virtio%u", dev->index);
    if (!ret) {
        virtio_reset_device(dev);
        if (dev->config->get_status(dev))
            ret = -EIO;
    }
    if (!ret) {
        virtio_add_status(dev, VIRTIO_CONFIG_S_ACKNOWLEDGE);
        ret = device_add(&dev->dev);
    }
    if (!ret)
        return 0;
    ida_free(&virtio_index_ida, dev->index);
failed:
    virtio_add_status(dev, VIRTIO_CONFIG_S_FAILED);
    return ret;
}
EXPORT_SYMBOL_GPL(register_virtio_device);

void unregister_virtio_device(struct virtio_device *dev)
{
    int index = dev->index;
    device_unregister(&dev->dev);
    ida_free(&virtio_index_ida, index);
}
EXPORT_SYMBOL_GPL(unregister_virtio_device);

int virtio_device_freeze(struct virtio_device *dev)
{
    struct virtio_driver *drv = dev->dev.driver ? drv_to_virtio(dev->dev.driver) : NULL;
    config_gate(dev, &dev->config_core_enabled, false);
    dev->failed = !!(dev->config->get_status(dev) & VIRTIO_CONFIG_S_FAILED);
    int ret = drv && drv->freeze ? drv->freeze(dev) : 0;
    if (ret)
        config_gate(dev, &dev->config_core_enabled, true);
    return ret;
}
EXPORT_SYMBOL_GPL(virtio_device_freeze);

int virtio_device_restore(struct virtio_device *dev)
{
    virtio_reset_device(dev);
    virtio_add_status(dev, VIRTIO_CONFIG_S_ACKNOWLEDGE);
    if (dev->failed)
        virtio_add_status(dev, VIRTIO_CONFIG_S_FAILED);
    if (!dev->dev.driver)
        return 0;
    struct virtio_driver *drv = drv_to_virtio(dev->dev.driver);
    virtio_add_status(dev, VIRTIO_CONFIG_S_DRIVER);
    int ret = dev->config->finalize_features(dev);
    if (!ret)
        ret = virtio_features_ok(dev);
    if (!ret && drv->restore)
        ret = drv->restore(dev);
    if (ret) {
        virtio_add_status(dev, VIRTIO_CONFIG_S_FAILED);
        return ret;
    }
    if (!(dev->config->get_status(dev) & VIRTIO_CONFIG_S_DRIVER_OK))
        virtio_device_ready(dev);
    config_gate(dev, &dev->config_core_enabled, true);
    return 0;
}
EXPORT_SYMBOL_GPL(virtio_device_restore);

static int __init virtio_init(void)
{
    return bus_register(&virtio_bus);
}
core_initcall(virtio_init);
