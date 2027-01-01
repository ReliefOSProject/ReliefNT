/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/acpi.h>
#include <asm/pci_x86.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/io.h>
#include <linux/stddef.h>
#include <reliefnt/mm.h>
#include <acpi/uacpi.h>
#include <uacpi/sleep.h>
#include "internal.h"

acpi_status acpi_reset(void)
{
    return acpi_result(uacpi_reboot());
}
EXPORT_SYMBOL(acpi_reset);

/** @brief Use the verified boot FADT when uACPI has yet to initialize. */
static void acpi_reboot_early(void)
{
    struct acpi_table_header *table;
    if (ACPI_FAILURE(acpi_get_table(ACPI_SIG_FADT, 0, &table))) return;
    const struct acpi_fadt *fadt = (const struct acpi_fadt *)table;
    struct acpi_gas reg = {0};
    u8 value = 0;
    if (table->length > offsetof(struct acpi_fadt, reset_value) &&
        (fadt->flags & ACPI_RESET_REG_SUP)) {
        reg = fadt->reset_reg;
        value = fadt->reset_value;
    }
    acpi_put_table(table);
    if (!reg.address || reg.register_bit_offset ||
        (reg.register_bit_width && reg.register_bit_width < 8)) return;

    switch (reg.address_space_id) {
    case UACPI_ADDRESS_SPACE_SYSTEM_IO:
        if (reg.address > UINT16_MAX) return;
        outb(value, (u16)reg.address);
        break;
    case UACPI_ADDRESS_SPACE_SYSTEM_MEMORY: {
        if (mm_phys_is_ram(reg.address, 1)) return;
        void __iomem *address = ioremap(reg.address, 1);
        if (!address) return;
        writeb(value, address);
        iounmap(address);
        break;
    }
    case UACPI_ADDRESS_SPACE_PCI_CONFIG: {
        unsigned int device = (reg.address >> 32) & 0xff;
        unsigned int function = (reg.address >> 16) & 0xff;
        unsigned int offset = reg.address & 0xffff;
        if (device > 31 || function > 7 || offset >= PCI_CFG_SPACE_SIZE ||
            raw_pci_write(0, 0, PCI_DEVFN(device, function), offset, 1, value)) return;
        break;
    }
    default:
        return;
    }
    udelay(1000);
}

/** @brief Request reset before or after the ACPI boot namespace is loaded. */
void acpi_reboot(void)
{
    if (uacpi_get_current_init_level() >= UACPI_INIT_LEVEL_SUBSYSTEM_INITIALIZED)
        acpi_reset();
    else
        acpi_reboot_early();
}
