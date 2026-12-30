/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_DEVICE_H
#define RELIEFNT_DRM_DEVICE_H
#include <drm/drm_mode_config.h>
#include <linux/device.h>
#include <linux/kref.h>
#include <linux/idr.h>

struct drm_device {
    struct kref ref;
    struct drm_card *core;
    struct device *dev;
    const struct drm_driver *driver;
    uint32_t driver_features;
    struct drm_minor *primary, *render;
    struct mutex master_mutex;
    struct drm_master *master;
    struct inode *anon_inode;
    struct drm_vma_offset_manager *vma_offset_manager;
    struct drm_vram_mm *vram_mm;
    struct drm_fb_helper *fb_helper;
    struct mutex object_name_lock;
    struct idr object_name_idr;
    spinlock_t event_lock, vbl_lock;
    bool vblank_disable_immediate;
    u32 max_vblank_count;
    struct list_head vblank_event_list;
    struct drm_vblank_crtc *vblank;
    unsigned int num_crtcs;
    struct mutex clientlist_mutex, filelist_mutex;
    struct list_head clientlist, filelist, filelist_internal;
    struct drm_mode_config mode_config;
    void *dev_private;
    bool registered, unplugged;
};
#endif
