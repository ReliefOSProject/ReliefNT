/* SPDX-License-Identifier: Apache-2.0 */
#include "fb_internal.h"
#include <linux/compiler.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/uaccess.h>

static struct fb_info *file_fb_info(struct file *file)
{
    struct fb_info *info = file->private_data;
    return info && READ_ONCE(registered_fb[info->node]) == info ? info : NULL;
}

static int fb_open(struct inode *inode, struct file *file)
{
    struct fb_info *info = get_fb_info(iminor(inode));
    if (IS_ERR_OR_NULL(info))
        return info ? PTR_ERR(info) : -ENODEV;
    int ret = -ENODEV;
    lock_fb_info(info);
    if (try_module_get(info->fbops->owner)) {
        file->private_data = info;
        ret = info->fbops->fb_open ? info->fbops->fb_open(info, 1) : 0;
        if (ret) {
            file->private_data = NULL;
            module_put(info->fbops->owner);
        }
    }
    unlock_fb_info(info);
    if (ret)
        put_fb_info(info);
    return ret;
}

static int fb_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct fb_info *info = file->private_data;
    struct module *owner = info->fbops->owner;
    lock_fb_info(info);
    if (info->fbops->fb_release)
        info->fbops->fb_release(info, 1);
    file->private_data = NULL;
    unlock_fb_info(info);
    put_fb_info(info);
    module_put(owner);
    return 0;
}

static loff_t fb_llseek(struct file *file, loff_t offset, int whence)
{
    struct fb_info *info = file_fb_info(file);
    if (!info)
        return -ENODEV;
    loff_t base;
    switch (whence) {
    case 0: base = 0; break;
    case 1: base = file->f_pos; break;
    case 2: base = info->screen_size ? info->screen_size : info->fix.smem_len; break;
    default: return -EINVAL;
    }
    if (__builtin_add_overflow(base, offset, &offset) || offset < 0)
        return -EINVAL;
    return file->f_pos = offset;
}

static ssize_t fb_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    struct fb_info *info = file_fb_info(file);
    if (!info) return -ENODEV;
    if (info->state != FBINFO_STATE_RUNNING) return -EPERM;
    return info->fbops->fb_read ? info->fbops->fb_read(info, buf, count, pos) : -EINVAL;
}

static ssize_t fb_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    struct fb_info *info = file_fb_info(file);
    if (!info) return -ENODEV;
    if (info->state != FBINFO_STATE_RUNNING) return -EPERM;
    return info->fbops->fb_write ? info->fbops->fb_write(info, buf, count, pos) : -EINVAL;
}

static int fb_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct fb_info *info = file_fb_info(file);
    if (!info)
        return -ENODEV;
    mutex_lock(&info->mm_lock);
    int ret = info->fbops->fb_mmap ? info->fbops->fb_mmap(info, vma) : -ENODEV;
    mutex_unlock(&info->mm_lock);
    return ret;
}

static long fb_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct fb_info *info = file_fb_info(file);
    if (!info) return -ENODEV;
    void __user *ptr = (void __user *)arg;
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    struct fb_cmap_user cmap;
    int ret;
    switch (cmd) {
    case FBIOGET_VSCREENINFO:
        lock_fb_info(info);
        var = info->var;
        unlock_fb_info(info);
        return copy_to_user(ptr, &var, sizeof(var)) ? -EFAULT : 0;
    case FBIOGET_FSCREENINFO:
        mutex_lock(&info->mm_lock);
        fix = info->fix;
        mutex_unlock(&info->mm_lock);
        return copy_to_user(ptr, &fix, sizeof(fix)) ? -EFAULT : 0;
    case FBIOPUT_VSCREENINFO:
    case FBIOPAN_DISPLAY:
        if (copy_from_user(&var, ptr, sizeof(var))) return -EFAULT;
        lock_fb_info(info);
        ret = cmd == FBIOPAN_DISPLAY ? fb_pan_display(info, &var) : fb_set_var(info, &var);
        unlock_fb_info(info);
        if (ret) return ret;
        return copy_to_user(ptr, &var, sizeof(var)) ? -EFAULT : 0;
    case FBIOGETCMAP:
    case FBIOPUTCMAP:
        if (copy_from_user(&cmap, ptr, sizeof(cmap))) return -EFAULT;
        return cmd == FBIOGETCMAP ? fb_cmap_to_user(&info->cmap, &cmap) :
                                    fb_set_user_cmap(&cmap, info);
    case FBIOBLANK:
        lock_fb_info(info);
        ret = fb_blank(info, arg);
        unlock_fb_info(info);
        return ret;
    default:
        if (!info->fbops->fb_ioctl)
            return -ENOTTY;
        lock_fb_info(info);
        ret = info->fbops->fb_ioctl(info, cmd, arg);
        unlock_fb_info(info);
        return ret;
    }
}

const struct file_operations fb_fops = {
    .open = fb_open, .release = fb_release, .llseek = fb_llseek,
    .read = fb_read, .write = fb_write, .unlocked_ioctl = fb_ioctl, .mmap = fb_mmap,
};
