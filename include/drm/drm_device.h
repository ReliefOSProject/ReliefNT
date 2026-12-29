/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_DRM_DEVICE_H
#define RELIEFNT_DRM_DEVICE_H
#include <drm/drm_mode_config.h>
#include <linux/device.h>
#include <linux/kref.h>
#include <reliefnt/pci.h>

struct drm_device {
    struct kref ref;
    struct drm_card *core;
    struct device *dev;
    struct pci_device pci;
    const struct drm_driver *driver;
    uint32_t driver_features;
    struct drm_minor *primary, *render;
    struct drm_master *master;
    struct drm_mode_config mode_config;
    void *dev_private;
    bool registered;
};
#endif
