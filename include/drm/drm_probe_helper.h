/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_PROBE_HELPER_H
#define RELIEFNT_DRM_PROBE_HELPER_H
struct drm_connector;
void drm_kms_helper_hotplug_event(struct drm_device *dev);
int drm_helper_probe_single_connector_modes(struct drm_connector *connector,
                                           unsigned int max_x, unsigned int max_y);
#endif
