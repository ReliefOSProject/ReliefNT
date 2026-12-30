/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DRM_FBDEV_SHMEM_H
#define DRM_FBDEV_SHMEM_H
struct drm_device;
void drm_fbdev_shmem_setup(struct drm_device *dev, unsigned int preferred_bpp);
#endif
