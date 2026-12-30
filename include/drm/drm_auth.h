/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRM_AUTH_H_
#define _DRM_AUTH_H_
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/list.h>

struct drm_device;
struct drm_file;

/** @brief Authentication namespace and lease tree for a primary node. */
struct drm_master {
    struct kref refcount;
    struct drm_device *dev;
    char *unique;
    int unique_len;
    struct idr magic_map;
    void *driver_priv;
    struct drm_master *lessor;
    int lessee_id;
    struct list_head lessee_list, lessees;
    struct idr leases, lessee_idr;
};

struct drm_master *drm_master_create(struct drm_device *dev);
struct drm_master *drm_master_get(struct drm_master *master);
struct drm_master *drm_file_get_master(struct drm_file *file);
void drm_master_put(struct drm_master **master);
bool drm_is_current_master(struct drm_file *file);
bool drm_master_internal_acquire(struct drm_device *dev);
void drm_master_internal_release(struct drm_device *dev);

#endif
