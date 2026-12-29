/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_MANAGED_H
#define RELIEFNT_DRM_MANAGED_H

#include <linux/slab.h>
struct drm_device;
typedef void (*drmres_release_t)(struct drm_device *dev, void *data);

/* Actions belong to the last DRM reference, including files and imported
 * buffers which outlive the PCI binding. They execute newest first. */
int __drmm_add_action(struct drm_device *dev, drmres_release_t action, void *data, const char *name);
int __drmm_add_action_or_reset(struct drm_device *dev, drmres_release_t action, void *data,
                               const char *name);
#define drmm_add_action(dev, action, data) __drmm_add_action(dev, action, data, #action)
#define drmm_add_action_or_reset(dev, action, data) \
    __drmm_add_action_or_reset(dev, action, data, #action)
void drmm_release_action(struct drm_device *dev, drmres_release_t action, void *data);
void *drmm_kmalloc(struct drm_device *dev, size_t size, gfp_t gfp);
void drmm_kfree(struct drm_device *dev, void *data);
char *drmm_kstrdup(struct drm_device *dev, const char *s, gfp_t gfp);
static inline void *drmm_kzalloc(struct drm_device *dev, size_t size, gfp_t gfp)
{
    return drmm_kmalloc(dev, size, gfp | __GFP_ZERO);
}
static inline void *drmm_kmalloc_array(struct drm_device *dev, size_t n, size_t size, gfp_t gfp)
{
    if (size && n > SIZE_MAX / size) return NULL;
    return drmm_kmalloc(dev, n * size, gfp);
}
static inline void *drmm_kcalloc(struct drm_device *dev, size_t n, size_t size, gfp_t gfp)
{
    return drmm_kmalloc_array(dev, n, size, gfp | __GFP_ZERO);
}
#endif
