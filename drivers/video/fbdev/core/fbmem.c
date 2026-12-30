/* SPDX-License-Identifier: Apache-2.0 */
#include "fb_internal.h"
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/major.h>
#include <linux/string.h>

struct fb_info *registered_fb[FB_MAX];
int num_registered_fb;
struct class *fb_class;
static DEFINE_MUTEX(registration_lock);

/** @brief Pin only the current occupant of the requested slot. */
struct fb_info *get_fb_info(unsigned int idx)
{
    if (idx >= FB_MAX)
        return ERR_PTR(-ENODEV);
    mutex_lock(&registration_lock);
    struct fb_info *info = registered_fb[idx];
    if (info)
        refcount_inc(&info->count);
    mutex_unlock(&registration_lock);
    return info;
}

void put_fb_info(struct fb_info *info)
{
    if (refcount_dec_and_test(&info->count) && info->fbops->fb_destroy)
        info->fbops->fb_destroy(info);
}

/** @brief Publish a framebuffer through the graphics class and character major 29. */
int register_framebuffer(struct fb_info *info)
{
    if (!info || !info->fbops || !fb_class)
        return -EINVAL;
    mutex_lock(&registration_lock);
    int idx = 0;
    while (idx < FB_MAX && registered_fb[idx])
        ++idx;
    int ret = 0;
    if (idx == FB_MAX) {
        ret = -ENXIO;
        goto out;
    }
    if (refcount_read(&info->count)) {
        ret = -EBUSY;
        goto out;
    }
    info->node = idx;
    refcount_set(&info->count, 1);
    mutex_init(&info->lock);
    mutex_init(&info->mm_lock);
    registered_fb[idx] = info;
    info->dev = device_create_with_groups(fb_class, info->device, MKDEV(FB_MAJOR, idx),
                                          info, fb_device_groups, "fb%d", idx);
    if (IS_ERR(info->dev)) {
        ret = PTR_ERR(info->dev);
        registered_fb[idx] = NULL;
        info->node = -1;
        info->dev = NULL;
        refcount_set(&info->count, 0);
    } else {
        ++num_registered_fb;
        fbcon_fb_registered(info);
    }
out:
    mutex_unlock(&registration_lock);
    return ret;
}
EXPORT_SYMBOL(register_framebuffer);

void unregister_framebuffer(struct fb_info *info)
{
    mutex_lock(&registration_lock);
    if (!info || (unsigned int)info->node >= FB_MAX || registered_fb[info->node] != info) {
        mutex_unlock(&registration_lock);
        return;
    }
    fbcon_fb_unregistered(info);
    registered_fb[info->node] = NULL;
    --num_registered_fb;
    device_unregister(info->dev);
    info->dev = NULL;
    mutex_unlock(&registration_lock);
    put_fb_info(info);
}
EXPORT_SYMBOL(unregister_framebuffer);

static void devm_unregister_framebuffer(void *data)
{
    unregister_framebuffer(data);
}

int devm_register_framebuffer(struct device *dev, struct fb_info *info)
{
    int ret = register_framebuffer(info);
    return ret ? ret : devm_add_action_or_reset(dev, devm_unregister_framebuffer, info);
}
EXPORT_SYMBOL(devm_register_framebuffer);

/** @brief Normalize a candidate mode, applying only immediate changes. */
int fb_set_var(struct fb_info *info, struct fb_var_screeninfo *var)
{
    if (!info->fbops->fb_check_var) {
        *var = info->var;
        return 0;
    }
    int ret = info->fbops->fb_check_var(var, info);
    if (ret || (var->activate & FB_ACTIVATE_MASK) != FB_ACTIVATE_NOW)
        return ret;
    if (!(var->activate & FB_ACTIVATE_FORCE) && !memcmp(&info->var, var, sizeof(*var)))
        return 0;
    struct fb_var_screeninfo saved = info->var;
    info->var = *var;
    if (info->fbops->fb_set_par)
        ret = info->fbops->fb_set_par(info);
    if (ret)
        info->var = saved;
    else
        *var = info->var;
    return ret;
}
EXPORT_SYMBOL(fb_set_var);

int fb_pan_display(struct fb_info *info, struct fb_var_screeninfo *var)
{
    bool wrap = var->vmode & FB_VMODE_YWRAP;
    unsigned int ystep = wrap ? info->fix.ywrapstep : info->fix.ypanstep;
    unsigned int height = wrap ? 0 : info->var.yres;
    if (!info->fbops->fb_pan_display ||
        (var->xoffset && (!info->fix.xpanstep || var->xoffset % info->fix.xpanstep)) ||
        (var->yoffset && (!ystep || var->yoffset % ystep)) ||
        info->var.xres > info->var.xres_virtual || height > info->var.yres_virtual ||
        var->xoffset > info->var.xres_virtual - info->var.xres ||
        var->yoffset > info->var.yres_virtual - height)
        return -EINVAL;
    int ret = info->fbops->fb_pan_display(var, info);
    if (!ret) {
        info->var.xoffset = var->xoffset;
        info->var.yoffset = var->yoffset;
        info->var.vmode = (info->var.vmode & ~FB_VMODE_YWRAP) | (var->vmode & FB_VMODE_YWRAP);
    }
    return ret;
}
EXPORT_SYMBOL(fb_pan_display);

int fb_blank(struct fb_info *info, int blank)
{
    if (blank > FB_BLANK_POWERDOWN)
        blank = FB_BLANK_POWERDOWN;
    return info->fbops->fb_blank ? info->fbops->fb_blank(blank, info) : -EINVAL;
}
EXPORT_SYMBOL(fb_blank);

static int __init fbmem_init(void)
{
    fb_class = class_create("graphics");
    if (IS_ERR(fb_class)) {
        int ret = PTR_ERR(fb_class);
        fb_class = NULL;
        return ret;
    }
    int ret = register_chrdev(FB_MAJOR, "fb", &fb_fops);
    if (ret < 0) {
        class_destroy(fb_class);
        fb_class = NULL;
        return ret;
    }
    return 0;
}
subsys_initcall(fbmem_init);
