/* SPDX-License-Identifier: Apache-2.0 */
#include "fb_internal.h"
#include <linux/errno.h>

#define FB_VALUE(name, format, value)                                        \
    static ssize_t name##_show(struct device *dev,                           \
                                struct device_attribute *attr, char *buf)     \
    {                                                                        \
        (void)attr;                                                          \
        struct fb_info *info = dev_get_drvdata(dev);                         \
        return sysfs_emit(buf, format "\n", value);                           \
    }                                                                        \
    static DEVICE_ATTR_RO(name)

FB_VALUE(name, "%.16s", info->fix.id);
FB_VALUE(bits_per_pixel, "%u", info->var.bits_per_pixel);
FB_VALUE(stride, "%u", info->fix.line_length);
FB_VALUE(state, "%u", info->state);

static ssize_t virtual_size_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct fb_info *info = dev_get_drvdata(dev);
    return sysfs_emit(buf, "%u,%u\n", info->var.xres_virtual, info->var.yres_virtual);
}
static DEVICE_ATTR_RO(virtual_size);

static ssize_t pan_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct fb_info *info = dev_get_drvdata(dev);
    return sysfs_emit(buf, "%u,%u\n", info->var.xoffset, info->var.yoffset);
}
static DEVICE_ATTR_RO(pan);

static struct attribute *fb_device_attrs[] = {
    &dev_attr_name.attr, &dev_attr_virtual_size.attr, &dev_attr_bits_per_pixel.attr,
    &dev_attr_stride.attr, &dev_attr_state.attr, &dev_attr_pan.attr, NULL,
};
static const struct attribute_group fb_device_group = { .attrs = fb_device_attrs };
const struct attribute_group *fb_device_groups[] = { &fb_device_group, NULL };
