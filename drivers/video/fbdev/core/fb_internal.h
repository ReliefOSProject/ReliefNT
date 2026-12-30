/* SPDX-License-Identifier: Apache-2.0 */
#ifndef FB_INTERNAL_H
#define FB_INTERNAL_H
#include <linux/fb.h>
extern const struct file_operations fb_fops;
extern const struct attribute_group *fb_device_groups[];
struct fb_info *get_fb_info(unsigned int idx);
void put_fb_info(struct fb_info *info);
void fbcon_update_screen(void);
int fbcon_fb_registered(struct fb_info *info);
void fbcon_fb_unregistered(struct fb_info *info);
#endif
