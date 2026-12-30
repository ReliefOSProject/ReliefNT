/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_ACPI_H
#define _ASM_X86_ACPI_H
#include <acpi/acpi.h>
struct boot_info;

/** @brief Save the EFI configuration table's physical RSDP before ExitBootServices. */
void efi_acpi_get_rsdp_addr(struct boot_info *boot);
void acpi_boot_table_init(const struct boot_info *boot);
int acpi_table_init(void);
bool x86_acpi_copy_rsdp(void *out, size_t size);
u32 x86_acpi_reservation_count(void);
bool x86_acpi_reservation(u32 index, u64 *start, u64 *bytes);
#ifdef CONFIG_ACPI
void acpi_reboot(void);
#else
static inline void acpi_reboot(void) { }
#endif
#endif
