/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ACPI_UACPI_H
#define ACPI_UACPI_H
/* The firmware interpreter uses these names for packed AML wire records.
 * Scope the wire-format tags to its own headers. Driver-visible ACPICA
 * structures represent decoded resources and have different layouts. */
#define acpi_resource_address uacpi_aml_resource_address
#define acpi_resource_address16 uacpi_aml_resource_address16
#define acpi_resource_address32 uacpi_aml_resource_address32
#define acpi_resource_address64 uacpi_aml_resource_address64
#define acpi_resource_dma uacpi_aml_resource_dma
#define acpi_resource_extended_irq uacpi_aml_resource_extended_irq
#define acpi_resource_fixed_dma uacpi_aml_resource_fixed_dma
#define acpi_resource_fixed_io uacpi_aml_resource_fixed_io
#define acpi_resource_fixed_memory32 uacpi_aml_resource_fixed_memory32
#define acpi_resource_generic_register uacpi_aml_resource_generic_register
#define acpi_resource_io uacpi_aml_resource_io
#define acpi_resource_irq uacpi_aml_resource_irq
#define acpi_resource_memory24 uacpi_aml_resource_memory24
#define acpi_resource_memory32 uacpi_aml_resource_memory32
#define acpi_mcfg_allocation uacpi_aml_mcfg_allocation
#include <uacpi/acpi.h>
#undef acpi_resource_address
#undef acpi_resource_address16
#undef acpi_resource_address32
#undef acpi_resource_address64
#undef acpi_resource_dma
#undef acpi_resource_extended_irq
#undef acpi_resource_fixed_dma
#undef acpi_resource_fixed_io
#undef acpi_resource_fixed_memory32
#undef acpi_resource_generic_register
#undef acpi_resource_io
#undef acpi_resource_irq
#undef acpi_resource_memory24
#undef acpi_resource_memory32
#undef acpi_mcfg_allocation
#endif
