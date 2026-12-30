/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __ACTBL2_H__
#define __ACTBL2_H__
#include <acpi/actbl.h>
#define ACPI_SIG_MADT "APIC"
#define ACPI_SIG_MCFG "MCFG"
#define ACPI_MADT_ENABLED 1U
#define ACPI_MADT_ONLINE_CAPABLE 2U
#define ACPI_MADT_PCAT_COMPAT 1U
enum acpi_madt_type {
    ACPI_MADT_TYPE_LOCAL_APIC = 0, ACPI_MADT_TYPE_IO_APIC = 1,
    ACPI_MADT_TYPE_INTERRUPT_OVERRIDE = 2, ACPI_MADT_TYPE_NMI_SOURCE = 3,
    ACPI_MADT_TYPE_LOCAL_APIC_NMI = 4, ACPI_MADT_TYPE_LOCAL_APIC_OVERRIDE = 5,
    ACPI_MADT_TYPE_LOCAL_X2APIC = 9, ACPI_MADT_TYPE_LOCAL_X2APIC_NMI = 10,
};
struct acpi_table_madt {
    struct acpi_table_header header;
    u32 address, flags;
} __attribute__((packed));
struct acpi_madt_local_apic {
    struct acpi_subtable_header header;
    u8 processor_id, id;
    u32 lapic_flags;
} __attribute__((packed));
struct acpi_madt_local_x2apic {
    struct acpi_subtable_header header;
    u16 reserved;
    u32 local_apic_id, lapic_flags, uid;
} __attribute__((packed));
struct acpi_madt_io_apic {
    struct acpi_subtable_header header;
    u8 id, reserved;
    u32 address, global_irq_base;
} __attribute__((packed));
struct acpi_madt_interrupt_override {
    struct acpi_subtable_header header;
    u8 bus, source_irq;
    u32 global_irq;
    u16 inti_flags;
} __attribute__((packed));

struct acpi_table_mcfg {
    struct acpi_table_header header;
    u8 reserved[8];
} __attribute__((packed));
struct acpi_mcfg_allocation {
    u64 address;
    u16 pci_segment;
    u8 start_bus_number, end_bus_number;
    u32 reserved;
} __attribute__((packed));
#endif
