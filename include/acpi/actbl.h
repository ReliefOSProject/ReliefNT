/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __ACTBL_H__
#define __ACTBL_H__
#include <acpi/actypes.h>

#define ACPI_SIG_RSDP "RSD PTR "
#define ACPI_SIG_RSDT "RSDT"
#define ACPI_SIG_XSDT "XSDT"
#define ACPI_SIG_FADT "FACP"
#define ACPI_SIG_DSDT "DSDT"
#define ACPI_SIG_SSDT "SSDT"
#define ACPI_SIG_FACS "FACS"

struct acpi_table_header {
    char signature[4];
    u32 length;
    u8 revision, checksum;
    char oem_id[6], oem_table_id[8];
    u32 oem_revision;
    char asl_compiler_id[4];
    u32 asl_compiler_revision;
} __attribute__((packed));
union acpi_name_union {
    u32 integer;
    char ascii[4];
};
struct acpi_table_desc {
    acpi_physical_address address;
    struct acpi_table_header *pointer;
    u32 length;
    union acpi_name_union signature;
    acpi_owner_id owner_id;
    u8 flags;
    u16 validation_count;
};
struct acpi_table_list {
    struct acpi_table_desc *tables;
    u32 current_table_count;
    u32 max_table_count;
    u8 flags;
};
extern struct acpi_table_list acpi_gbl_root_table_list;
#define ACPI_TABLE_ORIGIN_EXTERNAL_VIRTUAL 0
#define ACPI_TABLE_ORIGIN_INTERNAL_PHYSICAL 1
#define ACPI_TABLE_ORIGIN_INTERNAL_VIRTUAL 2
#define ACPI_TABLE_ORIGIN_MASK 3
#define ACPI_TABLE_IS_VERIFIED 4
#define ACPI_TABLE_IS_LOADED 8

struct acpi_table_rsdp {
    char signature[8];
    u8 checksum;
    char oem_id[6];
    u8 revision;
    u32 rsdt_physical_address, length;
    u64 xsdt_physical_address;
    u8 extended_checksum, reserved[3];
} __attribute__((packed));
struct acpi_subtable_header { u8 type, length; } __attribute__((packed));
#include <acpi/actbl2.h>
#endif
