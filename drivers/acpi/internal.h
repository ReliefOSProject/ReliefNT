/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ACPI_INTERNAL_H
#define RELIEFNT_ACPI_INTERNAL_H

#include <acpi/acpi.h>
#include <uacpi/uacpi.h>

acpi_status acpi_result(uacpi_status status);
uacpi_namespace_node *acpi_node(acpi_handle handle);
bool acpi_bus_initialized(void);
struct list_head;
struct acpi_device;
struct pci_bus;
int acpi_pci_root_resources(struct pci_bus *bus, struct acpi_device *adev);
int acpi_os_initialize(void);
int acpi_bus_scan(acpi_handle handle);
int acpi_extract_power_resources(struct acpi_device *adev, char *method, struct list_head *list);
void acpi_free_power_resources(struct list_head *list);
int acpi_power_on_list(struct list_head *list, bool initialize);
int acpi_power_off_list(struct list_head *list);
bool acpi_power_list_state(struct list_head *list);
void acpi_bus_init_power(struct acpi_device *adev);
void acpi_bus_free_power(struct acpi_device *adev);
void acpi_init_properties(struct acpi_device *adev);
void acpi_free_properties(struct acpi_device *adev);
void acpi_default_enumeration(void);
void acpi_ec_probe_boot(void);
void acpi_ec_install(void);

#endif
