/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_FB_H
#define _LINUX_FB_H
#include <uapi/linux/fb.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/refcount.h>

struct fb_info;
struct fb_fillrect;
struct fb_copyarea;
struct fb_image;
struct fb_cursor;
struct fb_cmap_user {
    u32 start, len;
    u16 __user *red, *green, *blue, *transp;
};

struct fb_ops {
    struct module *owner;
    int (*fb_open)(struct fb_info *, int);
    int (*fb_release)(struct fb_info *, int);
    ssize_t (*fb_read)(struct fb_info *, char __user *, size_t, loff_t *);
    ssize_t (*fb_write)(struct fb_info *, const char __user *, size_t, loff_t *);
    int (*fb_check_var)(struct fb_var_screeninfo *, struct fb_info *);
    int (*fb_set_par)(struct fb_info *);
    int (*fb_setcolreg)(unsigned int, unsigned int, unsigned int, unsigned int,
                        unsigned int, struct fb_info *);
    int (*fb_setcmap)(struct fb_cmap *, struct fb_info *);
    int (*fb_blank)(int, struct fb_info *);
    int (*fb_pan_display)(struct fb_var_screeninfo *, struct fb_info *);
    void (*fb_fillrect)(struct fb_info *, const struct fb_fillrect *);
    void (*fb_copyarea)(struct fb_info *, const struct fb_copyarea *);
    void (*fb_imageblit)(struct fb_info *, const struct fb_image *);
    int (*fb_cursor)(struct fb_info *, struct fb_cursor *);
    int (*fb_sync)(struct fb_info *);
    int (*fb_ioctl)(struct fb_info *, unsigned int, unsigned long);
    int (*fb_compat_ioctl)(struct fb_info *, unsigned int, unsigned long);
    int (*fb_mmap)(struct fb_info *, struct vm_area_struct *);
    void (*fb_destroy)(struct fb_info *);
};

#define FBINFO_VIRTFB 0x0004
#define FBINFO_STATE_RUNNING 0
#define FBINFO_STATE_SUSPENDED 1
struct fb_info {
    refcount_t count;
    int node, flags;
    int fbcon_rotate_hint;
    struct mutex lock, mm_lock;
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    struct fb_cmap cmap;
    struct list_head modelist;
    struct fb_videomode *mode;
    const struct fb_ops *fbops;
    struct device *device;
    struct device *dev;
    union {
        char __iomem *screen_base;
        char *screen_buffer;
    };
    unsigned long screen_size;
    void *pseudo_palette;
    u32 state;
    void *par;
};

extern struct class *fb_class;
extern struct fb_info *registered_fb[FB_MAX];
extern int num_registered_fb;
static inline void lock_fb_info(struct fb_info *info) { mutex_lock(&info->lock); }
static inline void unlock_fb_info(struct fb_info *info) { mutex_unlock(&info->lock); }

/** @brief Allocate a framebuffer descriptor with aligned driver storage in par. */
struct fb_info *framebuffer_alloc(size_t size, struct device *dev);
void framebuffer_release(struct fb_info *info);
int register_framebuffer(struct fb_info *info);
void unregister_framebuffer(struct fb_info *info);
int devm_register_framebuffer(struct device *dev, struct fb_info *info);
int fb_set_var(struct fb_info *info, struct fb_var_screeninfo *var);
int fb_pan_display(struct fb_info *info, struct fb_var_screeninfo *var);
int fb_blank(struct fb_info *info, int blank);
int fb_alloc_cmap(struct fb_cmap *cmap, int len, int transp);
void fb_dealloc_cmap(struct fb_cmap *cmap);
int fb_copy_cmap(const struct fb_cmap *from, struct fb_cmap *to);
int fb_set_cmap(struct fb_cmap *cmap, struct fb_info *info);
int fb_cmap_to_user(const struct fb_cmap *from, struct fb_cmap_user *to);
int fb_set_user_cmap(struct fb_cmap_user *cmap, struct fb_info *info);
ssize_t fb_io_read(struct fb_info *info, char __user *buf, size_t count, loff_t *ppos);
ssize_t fb_io_write(struct fb_info *info, const char __user *buf, size_t count, loff_t *ppos);
int fb_io_mmap(struct fb_info *info, struct vm_area_struct *vma);
#define __FB_DEFAULT_IOMEM_OPS_RDWR .fb_read = fb_io_read, .fb_write = fb_io_write
#define __FB_DEFAULT_IOMEM_OPS_MMAP .fb_mmap = fb_io_mmap
#endif
