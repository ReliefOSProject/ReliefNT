/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _DRM_LEASE_H_
#define _DRM_LEASE_H_
#include <linux/types.h>

struct drm_master;
struct drm_file;
struct drm_master *drm_lease_owner(struct drm_master *master);
void drm_lease_destroy(struct drm_master *master);
void drm_lease_revoke(struct drm_master *master);
bool drm_lease_held(struct drm_file *file, int id);
bool _drm_lease_held(struct drm_file *file, int id);
u32 drm_lease_filter_crtcs(struct drm_file *file, u32 crtcs);
#endif
