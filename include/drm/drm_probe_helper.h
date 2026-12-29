/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_PROBE_HELPER_H
#define RELIEFNT_DRM_PROBE_HELPER_H
struct drm_connector;
int drm_helper_probe_single_connector_modes(struct drm_connector *connector,
                                           unsigned int max_x, unsigned int max_y);
#endif
