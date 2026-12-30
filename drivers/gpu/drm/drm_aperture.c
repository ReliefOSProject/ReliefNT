/* SPDX-License-Identifier: Apache-2.0 */
#include <drm/drm_aperture.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <linux/aperture.h>
#include <linux/export.h>
#include <linux/platform_device.h>

int devm_aperture_acquire_from_firmware(struct drm_device *dev, resource_size_t base,
                                         resource_size_t size)
{
    if (!dev_is_platform(dev->dev)) return -EINVAL;
    return devm_aperture_acquire_for_platform_device(to_platform_device(dev->dev), base, size);
}
EXPORT_SYMBOL(devm_aperture_acquire_from_firmware);

int drm_aperture_remove_conflicting_framebuffers(resource_size_t base, resource_size_t size,
                                                 const struct drm_driver *driver)
{
    return aperture_remove_conflicting_devices(base, size, driver->name);
}
EXPORT_SYMBOL(drm_aperture_remove_conflicting_framebuffers);

int drm_aperture_remove_conflicting_pci_framebuffers(struct pci_dev *pdev,
                                                     const struct drm_driver *driver)
{
    return aperture_remove_conflicting_pci_devices(pdev, driver->name);
}
EXPORT_SYMBOL(drm_aperture_remove_conflicting_pci_framebuffers);
