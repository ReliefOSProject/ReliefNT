/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_SYNC_H
#define RELIEFNT_DRM_SYNC_H
#include <linux/dma-resv.h>
#include <drm/drm_syncobj.h>
int drm_syncobj_destroy(struct drm_file *file, uint32_t handle);
void drm_syncobj_release(struct drm_file *file);
#endif
