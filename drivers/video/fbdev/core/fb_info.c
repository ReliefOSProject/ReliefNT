/* SPDX-License-Identifier: Apache-2.0 */
#include "fb_internal.h"
#include <linux/export.h>
#include <linux/slab.h>

/** @copydoc framebuffer_alloc */
struct fb_info *framebuffer_alloc(size_t size, struct device *dev)
{
    const size_t offset = (sizeof(struct fb_info) + sizeof(long) - 1) & ~(sizeof(long) - 1);
    if (size > SIZE_MAX - offset)
        return NULL;
    struct fb_info *info = kzalloc(offset + size, GFP_KERNEL);
    if (!info)
        return NULL;
    info->node = -1;
    info->fbcon_rotate_hint = -1;
    info->device = dev;
    info->par = size ? (char *)info + offset : NULL;
    INIT_LIST_HEAD(&info->modelist);
    return info;
}
EXPORT_SYMBOL(framebuffer_alloc);

void framebuffer_release(struct fb_info *info)
{
    if (info && !refcount_read(&info->count))
        kfree(info);
}
EXPORT_SYMBOL(framebuffer_release);
