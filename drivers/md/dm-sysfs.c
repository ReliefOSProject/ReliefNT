/* SPDX-License-Identifier: Apache-2.0 */
#include "dm.h"

#define DM_ATTR(field, fmt, value)                                             \
    static ssize_t field##_show(struct device *dev, struct device_attribute *attr, char *buf) \
    {                                                                          \
        (void)attr;                                                            \
        struct mapped_device *md = dev_to_bdev(dev)->bd_disk->private_data;    \
        return sysfs_emit(buf, fmt "\n", (value));                             \
    }                                                                          \
    static DEVICE_ATTR_RO(field)

DM_ATTR(name, "%s", md->name);
DM_ATTR(uuid, "%s", md->uuid);
DM_ATTR(suspended, "%d", md->suspended);
DM_ATTR(use_blk_mq, "%d", !!md->disk->queue->mq_ops);

static struct attribute *dm_attrs[] = {
    &dev_attr_name.attr,
    &dev_attr_uuid.attr,
    &dev_attr_suspended.attr,
    &dev_attr_use_blk_mq.attr,
    NULL,
};

static const struct attribute_group dm_group = { .name = "dm", .attrs = dm_attrs };
const struct attribute_group *dm_groups[] = { &dm_group, NULL };
