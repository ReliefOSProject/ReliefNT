/* SPDX-License-Identifier: Apache-2.0 */
#include "services.h"
#include "drm_internal.h"
#include <reliefnt/graphics_service.h>
#include <reliefnt/moduleparam.h>

#ifdef CONFIG_DRM_VIRTIO_GPU
extern const struct pci_driver vg_pci_driver;
#endif
#ifdef CONFIG_DRM_VMWARE_SVGA
extern const struct pci_driver svga_pci_driver;
#endif
#ifdef CONFIG_DRM_INTEL_HD520
extern const struct pci_driver intel_hd520_pci_driver;
#endif

static const struct pci_driver *const drivers[] = {
#ifdef CONFIG_DRM_VIRTIO_GPU
    &vg_pci_driver,
#endif
#ifdef CONFIG_DRM_VMWARE_SVGA
    &svga_pci_driver,
#endif
#ifdef CONFIG_DRM_INTEL_HD520
    &intel_hd520_pci_driver,
#endif
    NULL,
};

static uint32_t process_retirements(uint32_t budget)
{
    static unsigned first;
    unsigned processed = 0, start = first;
    /* Rotate the starting card so a busy queue cannot starve another GPU. */
    for (unsigned n = 0; n < 64 && processed < budget; ++n) {
        unsigned index = (start + n) % 64;
        struct drm_minor *minor = drm_minor_lookup(index);
        if (!minor) continue;
        if (drm_kms_drain_commit(minor->dev)) ++processed;
        if (processed < budget && minor->dev->driver->retire)
            processed += minor->dev->driver->retire(minor->dev, budget - processed);
        first = (index + 1) % 64;
    }
    return processed;
}

static int next_card(uint32_t first, struct graphics_card_info *out)
{
    struct drm_device *dev = drm_next_device(first);
    if (!dev) return -ENODEV;
    *out = (struct graphics_card_info){.pci = dev->pci, .card = dev->primary->index,
                                      .render = -1};
    if (dev->render && (!dev->driver->render_ready || dev->driver->render_ready(dev)))
        out->render = dev->render->index;
    return 0;
}

static int card_connector(uint32_t card, uint32_t index, struct graphics_connector_info *out)
{
    struct drm_minor *minor = drm_minor_lookup(card);
    if (!minor || minor->type != DRM_MINOR_PRIMARY) return -ENODEV;
    const struct drm_driver *driver = minor->dev->driver;
    return driver->connector_info ? driver->connector_info(minor->dev, index, out) : -ENODEV;
}

static int connector_info(uint32_t index, struct graphics_connector_info *out)
{
    struct drm_device *dev = drm_device_get();
    const struct drm_driver *driver = dev ? dev->driver : NULL;
    return driver && driver->connector_info ? driver->connector_info(dev, index, out) : -ENODEV;
}

static void panic_prepare(void)
{
    struct drm_device *dev = drm_device_get();
    const struct drm_driver *driver = dev ? dev->driver : NULL;
    if (driver && driver->panic_prepare)
        driver->panic_prepare(dev);
}

static void panic_damage(uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    struct drm_device *dev = drm_device_get();
    const struct drm_driver *driver = dev ? dev->driver : NULL;
    if (driver && driver->panic_damage)
        driver->panic_damage(dev, x, y, width, height);
}

static void panic_present(void)
{
    struct drm_device *dev = drm_device_get();
    const struct drm_driver *driver = dev ? dev->driver : NULL;
    if (driver && driver->panic_present)
        driver->panic_present(dev);
}

/* Readonly boot parameter, parsed identically in y and m builds. */
static bool faildiag;
module_param(faildiag, bool, 0400);
MODULE_PARM_DESC(faildiag, "Enable bounded DRM failure diagnostics at initialization");

static const struct graphics_service_operations drm_core_operations = {
    .is_registered = drm_device_is_registered, .render_node_ready = drm_device_render_node_ready,
    .pci_identity = drm_device_pci_identity, .kms_scanout_active = drm_device_kms_scanout_active,
    .kms_vt_release = drm_device_kms_vt_release, .process_retirements = process_retirements,
    .panic_prepare = panic_prepare, .panic_damage = panic_damage, .panic_present = panic_present,
    .connector_info = connector_info, .next_card = next_card, .card_connector = card_connector,
};
static const struct kernel_service_descriptor drm_core_provider = {
    .operations = &drm_core_operations, .owner = THIS_MODULE,
};

/* Registration belongs to the PCI driver. Each binding lives in the matched
 * pci_dev, so a failed function never prevents probing a different function. */
struct display_binding {
    struct pci_driver pci;
    int (*probe)(struct pci_dev *, const struct pci_device_id *);
    int error;
};
static struct display_binding bindings[sizeof(drivers) / sizeof(drivers[0])];
static unsigned registered_drivers;

static int display_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct display_binding *binding = container_of(pdev->driver, struct display_binding, pci);
    int ret = binding->probe(pdev, id);
    if (ret && ret != -ENODEV && !binding->error) binding->error = ret;
    return ret;
}

static void stop_display(struct drm_device *dev)
{
    drm_kms_cancel_commit(dev, NULL);
    if (dev->driver->kms_vt_release) dev->driver->kms_vt_release(dev);
    if (dev->driver->stop) dev->driver->stop(dev);
    drm_device_detach(dev);
}

static void display_remove(struct pci_dev *pdev)
{
    struct drm_device *dev = pci_get_drvdata(pdev);
    if (dev) stop_display(dev);
}

static void stop_displays(void)
{
    while (registered_drivers)
        pci_unregister_driver(&bindings[--registered_drivers].pci);
    /* Manually attached PCI controllers have no registered binding. */
    for (struct drm_device *dev = drm_next_device(0); dev;) {
        unsigned next = dev->primary->index + 1;
        if (dev_get_drvdata(dev->dev) == dev) stop_display(dev);
        dev = drm_next_device(next);
    }
}

int drm_core_services_start(void)
{
    int first_error = 0;
    for (unsigned i = 0; drivers[i]; ++i) {
        struct display_binding *binding = &bindings[i];
        *binding = (struct display_binding){
            .pci = *drivers[i], .probe = drivers[i]->probe,
        };
        binding->pci.probe = display_probe;
        binding->pci.remove = display_remove;
        int ret = pci_register_driver(&binding->pci);
        if (ret) {
            stop_displays();
            return ret;
        }
        ++registered_drivers;
        if (!first_error) first_error = binding->error;
    }
    if (!drm_device_get() && first_error) {
        stop_displays();
        return first_error;
    }
    drm_faildiag_configure(faildiag ? "drm.faildiag=1" : NULL);
    int ret = graphics_service_register(&drm_core_provider);
    if (ret) stop_displays();
    return ret;
}

void drm_core_services_stop(void)
{
    (void)graphics_service_unregister(&drm_core_provider);
    stop_displays();
}
