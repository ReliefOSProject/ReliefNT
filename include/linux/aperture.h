/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_APERTURE_H
#define _LINUX_APERTURE_H
#include <linux/types.h>
struct pci_dev;
struct platform_device;
int devm_aperture_acquire_for_platform_device(struct platform_device *pdev,
                                               resource_size_t base, resource_size_t size);
int aperture_remove_conflicting_devices(resource_size_t base, resource_size_t size,
                                        const char *name);
int aperture_remove_conflicting_pci_devices(struct pci_dev *pdev, const char *name);
static inline int aperture_remove_all_conflicting_devices(const char *name)
{
    return aperture_remove_conflicting_devices(0, (resource_size_t)-1, name);
}
#endif
