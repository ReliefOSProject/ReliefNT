/* SPDX-License-Identifier: Apache-2.0 */
#include "pci.h"
#include <linux/acpi.h>
#include <linux/pm_wakeup.h>

bool acpi_pci_power_manageable(struct pci_dev *dev)
{
    struct acpi_device *adev = ACPI_COMPANION(&dev->dev);
    return adev && acpi_device_power_manageable(adev);
}

pci_power_t acpi_pci_get_power_state(struct pci_dev *dev)
{
    int value;
    if (!acpi_pci_power_manageable(dev) ||
        acpi_device_get_power(ACPI_COMPANION(&dev->dev), &value)) return PCI_UNKNOWN;
    return value >= ACPI_STATE_D0 && value <= ACPI_STATE_D3_COLD ? value : PCI_UNKNOWN;
}

void acpi_pci_refresh_power_state(struct pci_dev *dev)
{
    if (acpi_pci_power_manageable(dev))
        acpi_device_update_power(ACPI_COMPANION(&dev->dev), NULL);
}

int acpi_pci_set_power_state(struct pci_dev *dev, pci_power_t state)
{
    if (!acpi_pci_power_manageable(dev)) return -ENODEV;
    if (state < PCI_D0 || state > PCI_D3cold) return -EINVAL;
    struct acpi_device *adev = ACPI_COMPANION(&dev->dev);
    if (!adev->power.states[state].flags.valid) return -ENODEV;
    return acpi_device_set_power(adev, state);
}

pci_power_t acpi_pci_choose_state(struct pci_dev *dev)
{
    if (!acpi_pci_power_manageable(dev)) return PCI_POWER_ERROR;
    struct acpi_device *adev = ACPI_COMPANION(&dev->dev);
    int max = dev->no_d3cold || !dev->d3cold_allowed ? PCI_D3hot : PCI_D3cold;
    if (device_may_wakeup(&dev->dev)) {
        unsigned long long limit;
        if (ACPI_SUCCESS(acpi_evaluate_integer(adev->handle, "_S0W", NULL, &limit)) &&
            limit < (u64)max) max = (int)limit;
    }
    for (int target = max; target >= PCI_D0; --target) {
        if (dev->pm_cap && ((target == PCI_D1 && !dev->d1_support) ||
                            (target == PCI_D2 && !dev->d2_support))) continue;
        if (adev->power.states[target].flags.valid) return target;
    }
    return PCI_POWER_ERROR;
}

int pci_dev_acpi_reset(struct pci_dev *dev, bool probe)
{
    acpi_handle handle = ACPI_HANDLE(&dev->dev);
    if (!handle || !acpi_has_method(handle, "_RST")) return -ENOTTY;
    if (probe) return 0;
    return ACPI_SUCCESS(acpi_evaluate_object(handle, "_RST", NULL, NULL)) ? 0 : -ENOTTY;
}
