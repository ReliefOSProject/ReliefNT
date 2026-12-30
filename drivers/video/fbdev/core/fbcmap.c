/* SPDX-License-Identifier: Apache-2.0 */
#include "fb_internal.h"
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

void fb_dealloc_cmap(struct fb_cmap *cmap)
{
    kfree(cmap->red);
    kfree(cmap->green);
    kfree(cmap->blue);
    kfree(cmap->transp);
    *cmap = (struct fb_cmap){0};
}
EXPORT_SYMBOL(fb_dealloc_cmap);

int fb_alloc_cmap(struct fb_cmap *cmap, int len, int transp)
{
    if (len < 0)
        return -EINVAL;
    if (!len) {
        fb_dealloc_cmap(cmap);
        return 0;
    }
    struct fb_cmap map = { .len = len };
    map.red = kcalloc(len, sizeof(u16), GFP_KERNEL);
    map.green = kcalloc(len, sizeof(u16), GFP_KERNEL);
    map.blue = kcalloc(len, sizeof(u16), GFP_KERNEL);
    if (transp)
        map.transp = kcalloc(len, sizeof(u16), GFP_KERNEL);
    if (!map.red || !map.green || !map.blue || (transp && !map.transp)) {
        fb_dealloc_cmap(&map);
        return -ENOMEM;
    }
    for (int i = 0; i < len && i < 16; ++i) {
        u16 light = (i & 8) ? 0x5555 : 0;
        map.red[i] = light + ((i & 4) ? 0xaaaa : 0);
        map.green[i] = light + ((i & 2) ? 0xaaaa : 0);
        map.blue[i] = light + ((i & 1) ? 0xaaaa : 0);
    }
    if (len == 2)
        map.red[1] = map.green[1] = map.blue[1] = 0xffff;
    fb_dealloc_cmap(cmap);
    *cmap = map;
    return 0;
}
EXPORT_SYMBOL(fb_alloc_cmap);

/* Compute the byte count of the common interval without wrapping start+len. */
static size_t cmap_span(const struct fb_cmap *from, u32 start, u32 len, u32 *src, u32 *dst)
{
    *src = start > from->start ? start - from->start : 0;
    *dst = from->start > start ? from->start - start : 0;
    if (*src >= from->len || *dst >= len)
        return 0;
    u32 n = from->len - *src;
    if (n > len - *dst) n = len - *dst;
    return n * sizeof(u16);
}

int fb_copy_cmap(const struct fb_cmap *from, struct fb_cmap *to)
{
    u32 src, dst;
    size_t size = cmap_span(from, to->start, to->len, &src, &dst);
    if (!size) return -EINVAL;
    memcpy(to->red + dst, from->red + src, size);
    memcpy(to->green + dst, from->green + src, size);
    memcpy(to->blue + dst, from->blue + src, size);
    if (from->transp && to->transp)
        memcpy(to->transp + dst, from->transp + src, size);
    return 0;
}
EXPORT_SYMBOL(fb_copy_cmap);

int fb_cmap_to_user(const struct fb_cmap *from, struct fb_cmap_user *to)
{
    u32 src, dst;
    size_t size = cmap_span(from, to->start, to->len, &src, &dst);
    if (!size) return -EINVAL;
    if (copy_to_user(to->red + dst, from->red + src, size) ||
        copy_to_user(to->green + dst, from->green + src, size) ||
        copy_to_user(to->blue + dst, from->blue + src, size) ||
        (from->transp && to->transp && copy_to_user(to->transp + dst, from->transp + src, size)))
        return -EFAULT;
    return 0;
}

int fb_set_cmap(struct fb_cmap *cmap, struct fb_info *info)
{
    if (cmap->start > INT32_MAX || cmap->len > UINT32_MAX - cmap->start)
        return -EINVAL;
    if (info->fbops->fb_setcmap) {
        int ret = info->fbops->fb_setcmap(cmap, info);
        if (ret) return ret;
    } else if (info->fbops->fb_setcolreg) {
        for (u32 i = 0; i < cmap->len; ++i) {
            u16 a = cmap->transp ? cmap->transp[i] : 0xffff;
            if (info->fbops->fb_setcolreg(cmap->start + i, cmap->red[i], cmap->green[i],
                                            cmap->blue[i], a, info))
                break;
        }
    } else {
        return -EINVAL;
    }
    return fb_copy_cmap(cmap, &info->cmap);
}
EXPORT_SYMBOL(fb_set_cmap);

int fb_set_user_cmap(struct fb_cmap_user *cmap, struct fb_info *info)
{
    if (cmap->len > INT32_MAX / sizeof(u16))
        return -E2BIG;
    if (!cmap->len || cmap->start >= info->cmap.len || cmap->len > info->cmap.len - cmap->start)
        return -EINVAL;
    struct fb_cmap data = {0};
    int ret = fb_alloc_cmap(&data, cmap->len, cmap->transp != NULL);
    if (ret) return ret;
    data.start = cmap->start;
    size_t bytes = data.len * sizeof(u16);
    if (copy_from_user(data.red, cmap->red, bytes) ||
        copy_from_user(data.green, cmap->green, bytes) ||
        copy_from_user(data.blue, cmap->blue, bytes) ||
        (data.transp && copy_from_user(data.transp, cmap->transp, bytes))) {
        ret = -EFAULT;
    } else {
        lock_fb_info(info);
        ret = fb_set_cmap(&data, info);
        unlock_fb_info(info);
    }
    fb_dealloc_cmap(&data);
    return ret;
}
