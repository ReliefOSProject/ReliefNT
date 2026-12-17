/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ACPI_PLATFORM_H
#define RELIEFNT_ACPI_PLATFORM_H

#include <reliefnt/types.h>

#define ACPI_SCI_VECTOR 0x49

uint64_t power_acpi_rsdp_address(void);
bool power_acpi_copy_rsdp(void *buffer, size_t capacity);
bool ioapic_route_sci(uint32_t irq, bool enable);
bool irq_acpi_uses_ioapic(void);
/* SCI is routed to the BSP. Only a BSP task installs and removes the handler. */
bool irq_acpi_install(uint32_t irq, void (*handler)(void *), void *context);
void irq_acpi_remove(uint32_t irq);

#endif
