/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/sprintf.h>
#include "drm_sysfs.h"
#include <drm/drm_device.h>
#include <linux/compiler.h>
#include <linux/string.h>

struct class *drm_class;
EXPORT_SYMBOL(drm_class);

static char *drm_devnode(const struct device *dev, umode_t *mode)
{
    if (mode) *mode = 0660;
    return kasprintf(GFP_KERNEL, "dri/%s", dev_name(dev));
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct drm_connector *conn = dev_get_drvdata(dev);
    enum drm_connector_status status = READ_ONCE(conn->status);
    const char *text = status == connector_status_connected ? "connected" :
                       status == connector_status_disconnected ? "disconnected" : "unknown";
    return sysfs_emit(buf, "%s\n", text);
}
static DEVICE_ATTR_RO(status);

static ssize_t enabled_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct drm_connector *conn = dev_get_drvdata(dev);
    return sysfs_emit(buf, "%s\n", READ_ONCE(conn->encoder) ? "enabled" : "disabled");
}
static DEVICE_ATTR_RO(enabled);

static ssize_t dpms_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    static const char *const states[] = { "On", "Standby", "Suspend", "Off" };
    struct drm_connector *conn = dev_get_drvdata(dev);
    unsigned int state = READ_ONCE(conn->dpms);
    return sysfs_emit(buf, "%s\n", state < 4 ? states[state] : "Unknown");
}
static DEVICE_ATTR_RO(dpms);

static ssize_t modes_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct drm_connector *conn = dev_get_drvdata(dev);
    struct drm_display_mode *mode;
    int n = 0;
    mutex_lock(&conn->dev->mode_config.mutex);
    list_for_each_entry(mode, &conn->modes, head)
        n += sysfs_emit_at(buf, n, "%s\n", mode->name);
    mutex_unlock(&conn->dev->mode_config.mutex);
    return n;
}
static DEVICE_ATTR_RO(modes);

static ssize_t connector_id_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct drm_connector *conn = dev_get_drvdata(dev);
    return sysfs_emit(buf, "%u\n", conn->base.id);
}
static DEVICE_ATTR_RO(connector_id);

static ssize_t edid_read(struct file *file, struct kobject *kobj, struct bin_attribute *attr,
                         char *buf, loff_t offset, size_t count)
{
    (void)file;
    (void)attr;
    if (offset < 0) return -EINVAL;
    struct drm_connector *conn = dev_get_drvdata(kobj_to_dev(kobj));
    mutex_lock(&conn->dev->mode_config.mutex);
    struct drm_property_blob *blob = conn->edid_blob_ptr;
    if (!blob || (size_t)offset >= blob->length) count = 0;
    else {
        if (count > blob->length - offset) count = blob->length - offset;
        memcpy(buf, (char *)blob->data + offset, count);
    }
    mutex_unlock(&conn->dev->mode_config.mutex);
    return count;
}
static BIN_ATTR_RO(edid, 0);

static umode_t connector_visible(struct kobject *obj, struct attribute *attr, int i)
{
    (void)i;
    const struct device *dev = kobj_to_dev(obj);
    return dev->type && !strcmp(dev->type->name, "drm_connector") ? attr->mode : 0;
}

static umode_t connector_bin_visible(struct kobject *obj, struct bin_attribute *attr, int i)
{
    return connector_visible(obj, &attr->attr, i);
}

static struct attribute *connector_attrs[] = {
    &dev_attr_status.attr, &dev_attr_enabled.attr, &dev_attr_dpms.attr,
    &dev_attr_modes.attr, &dev_attr_connector_id.attr, NULL,
};
static struct bin_attribute *connector_bin_attrs[] = { &bin_attr_edid, NULL };
static const struct attribute_group connector_group = {
    .attrs = connector_attrs, .bin_attrs = connector_bin_attrs,
    .is_visible = connector_visible, .is_bin_visible = connector_bin_visible,
};
__ATTRIBUTE_GROUPS(connector);

/* The class owns the /sys/class/drm namespace across GPU driver reloads. */
static int __init drm_sysfs_init(void)
{
    struct class *cls = class_create("drm");
    if (IS_ERR(cls)) return PTR_ERR(cls);
    cls->devnode = drm_devnode;
    cls->dev_groups = connector_groups;
    drm_class = cls;
    int rc = drm_panic_init();
    if (rc) {
        class_destroy(cls);
        drm_class = NULL;
    }
    return rc;
}
subsys_initcall(drm_sysfs_init);
