/* SPDX-License-Identifier: Apache-2.0 */
#include "platform.h"
#include "protocol.h"
#include <reliefnt/driver_module.h>
#include <reliefnt/heap.h>
#include <linux/errno.h>

static struct iwl9000_device *devices;

/** @brief Match the confirmed Dell AC 9462 CNVi identity without claiming siblings.
 * @param api Size-checked PCI services. @param pci Borrowed enumerated function.
 * @return True for Intel A370 with subsystem 8086:42a4 and revision 10.
 */
static bool device_matches(const struct reliefos_driver_kernel_api *api,
                            const struct reliefos_driver_pci_device *pci)
{
    return pci->vendor_id == 0x8086 && pci->device_id == 0xa370 &&
           pci->class_code == 2 && pci->subclass == 0x80 && !(pci->header_type & 0x7fu) &&
           api->pci_read32(pci->bus, pci->slot, pci->function, 0x2c) == 0x42a48086 &&
           (api->pci_read32(pci->bus, pci->slot, pci->function, 8) & 0xffu) == 0x10;
}

/** @brief Initialize matched controllers under manager-protected init admission.
 * @param api Retained size/version-checked core services. @return Zero or errno.
 * Firmware initialization is synchronous before COMING module publication.
 * Resource failures retain unsafe devices for the manager's fini retry.
 * Controller storage is initialized in place to keep large firmware and
 * receive caches off the boot/kernel-thread stack. Production failures log
 * bounded transport, command, NVM and RX-header diagnostics before retirement.
 */
static int iwl9000_start(const struct reliefos_driver_kernel_api *api)
{
    if (!api || api->abi_version != RELIEFOS_DRIVER_ABI_VERSION ||
        api->struct_size < RELIEFOS_DRIVER_PHYS_MAP_API_SIZE || !api->pci_enumerate ||
        !api->pci_read16 || !api->pci_write16 || !api->pci_read32 ||
        !api->map_mmio || !api->unmap_mmio || !api->alloc_dma || !api->free_dma ||
        !api->phys_to_virt || !api->request_pci_irq || !api->free_pci_irq ||
        !api->sleep_ms || !api->console_log || !api->report_teardown_failure)
        return -EINVAL;
    int first_error = -ENODEV;
    uint32_t initialized = 0;
    for (uint32_t index = 0;; ++index) {
        struct reliefos_driver_pci_device pci;
        int rc = api->pci_enumerate(index, &pci);
        if (rc == -ENODEV) break;
        if (rc) return rc;
        if (!device_matches(api, &pci)) continue;
        struct iwl9000_device *device = kernel_malloc(sizeof(*device));
        if (!device) return -ENOMEM;
        __builtin_memset(device, 0, sizeof(*device));
        device->api = api;
        device->pci = pci;
        device->next = devices;
        devices = device;
        uint64_t execution_flags;
        kernel_execution_lock_irqsave(&execution_flags);
        rc = iwl9000_platform_open(device);
        if (!rc) rc = iwl9000_netdev_open(device, THIS_MODULE);
        if (rc) {
            api->console_log(CONSOLE_LOG_WARN, "[iwl9000] %02x:%02x.%u phase=%u init=%d\n",
                              pci.bus, pci.slot, pci.function, device->radio.phase, rc);
            iwl9000_platform_diagnose(device, rc);
            first_error = rc;
            int stopped = iwl9000_platform_close(device);
            kernel_execution_unlock_irqrestore(execution_flags);
            if (stopped) return stopped;
            devices = device->next;
            kernel_free(device);
            continue;
        }
        kernel_execution_unlock_irqrestore(execution_flags);
        api->console_log(CONSOLE_LOG_INFO,
                          "[iwl9000] %02x:%02x.%u AC 9462 station ifindex=%u initialized\n",
                          pci.bus, pci.slot, pci.function, device->ifindex);
        ++initialized;
    }
    return initialized ? 0 : first_error;
}

/** @brief Retire all admitted controllers and report unsafe STOP retention. */
static void iwl9000_stop(void)
{
    struct iwl9000_device **link = &devices;
    while (*link) {
        struct iwl9000_device *device = *link;
        uint64_t execution_flags;
        kernel_execution_lock_irqsave(&execution_flags);
        int rc = iwl9000_platform_close(device);
        kernel_execution_unlock_irqrestore(execution_flags);
        if (rc) {
            device->api->report_teardown_failure(rc);
            link = &device->next;
        } else {
            *link = device->next;
            kernel_free(device);
        }
    }
}

static const struct reliefos_driver_module iwl9000_driver = {
    .magic = RELIEFOS_DRIVER_MODULE_MAGIC, .abi_version = RELIEFOS_DRIVER_ABI_VERSION,
    .struct_size = sizeof(iwl9000_driver), .kind = RELIEFOS_DRIVER_KIND_NETWORK,
    .name = "iwl9000", .version = 1, .init = iwl9000_start, .fini = iwl9000_stop,
};

/** @brief Register the AC 9462 descriptor under its actual code owner.
 * @return Zero or native module/driver initialization errno.
 */
static int iwl9000_register(void)
{
    return driver_module_register(&iwl9000_driver, THIS_MODULE);
}

/** @brief Native exit after the driver manager drains all owned resources. */
static void iwl9000_exit(void)
{
}

module_init(iwl9000_register);
module_exit(iwl9000_exit);
MODULE_LICENSE("Apache-2.0 AND ISC AND BSD-3-Clause AND MIT");
MODULE_DESCRIPTION("ReliefNT Intel AC 9462 CNVi station");
MODULE_ALIAS("pci:v00008086d0000A370sv00008086sd000042A4bc02sc80i*");
