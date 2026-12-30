/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __ACTYPES_H__
#define __ACTYPES_H__
#include <linux/types.h>
typedef u32 acpi_status;
typedef u16 acpi_owner_id;
#define ACPI_STATE_S0 0
#define ACPI_STATE_S1 1
#define ACPI_STATE_S2 2
#define ACPI_STATE_S3 3
#define ACPI_STATE_S4 4
#define ACPI_STATE_S5 5
#define ACPI_S_STATE_COUNT 6
typedef u32 acpi_object_type;
typedef u64 acpi_physical_address;
typedef u64 acpi_io_address;
typedef u8 acpi_adr_space_type;
typedef void *acpi_handle;
typedef char *acpi_string;
typedef size_t acpi_size;

#define ACPI_ADR_SPACE_SYSTEM_MEMORY 0
#define ACPI_ADR_SPACE_SYSTEM_IO 1
#define ACPI_ADR_SPACE_PCI_CONFIG 2
#define ACPI_ADR_SPACE_EC 3
#define ACPI_ADR_SPACE_SMBUS 4
#define ACPI_ADR_SPACE_SYSTEM_CMOS 5
#define ACPI_ADR_SPACE_PCI_BAR_TARGET 6
#define ACPI_ADR_SPACE_IPMI 7
#define ACPI_ADR_SPACE_GPIO 8
#define ACPI_ADR_SPACE_GSBUS 9
#define ACPI_ADR_SPACE_PCC 10
#define ACPI_READ 0
#define ACPI_WRITE 1
#define ACPI_IO_MASK 1
#define ACPI_REGION_ACTIVATE 0
#define ACPI_REGION_DEACTIVATE 1
#define ACPI_DEFAULT_HANDLER NULL
typedef acpi_status (*acpi_adr_space_handler)(u32, acpi_physical_address, u32, u64 *, void *, void *);
typedef acpi_status (*acpi_adr_space_setup)(acpi_handle, u32, void *, void **);
typedef void (*acpi_object_handler)(acpi_handle, void *);
struct acpi_connection_info {
    u8 *connection;
    u16 length;
    u8 access_length;
};

#define ACPI_ROOT_OBJECT ((acpi_handle)(uintptr_t)-1)
#define ACPI_TYPE_ANY 0
#define ACPI_TYPE_INTEGER 1
#define ACPI_TYPE_STRING 2
#define ACPI_TYPE_BUFFER 3
#define ACPI_TYPE_PACKAGE 4
#define ACPI_TYPE_DEVICE 6
#define ACPI_TYPE_METHOD 8
#define ACPI_TYPE_POWER 11
#define ACPI_TYPE_PROCESSOR 12
#define ACPI_TYPE_THERMAL 13
#define ACPI_TYPE_LOCAL_REFERENCE 20
#define ACPI_STATE_D0 0
#define ACPI_STATE_D1 1
#define ACPI_STATE_D2 2
#define ACPI_STATE_D3_HOT 3
#define ACPI_STATE_D3 4
#define ACPI_STATE_D3_COLD ACPI_STATE_D3
#define ACPI_D_STATES_MAX ACPI_STATE_D3
#define ACPI_D_STATE_COUNT (ACPI_D_STATES_MAX + 1)
#define ACPI_STATE_UNKNOWN 0xff
#define ACPI_SYSTEM_NOTIFY 1
#define ACPI_DEVICE_NOTIFY 2
#define ACPI_ALL_NOTIFY (ACPI_SYSTEM_NOTIFY | ACPI_DEVICE_NOTIFY)

union acpi_object {
    acpi_object_type type;
    struct { acpi_object_type type; u64 value; } integer;
    struct { acpi_object_type type; u32 length; char *pointer; } string;
    struct { acpi_object_type type; u32 length; u8 *pointer; } buffer;
    struct { acpi_object_type type; u32 count; union acpi_object *elements; } package;
    struct { acpi_object_type type, actual_type; acpi_handle handle; } reference;
    struct { acpi_object_type type; u32 proc_id; acpi_io_address pblk_address; u32 pblk_length; } processor;
    struct { acpi_object_type type; u32 system_level, resource_order; } power_resource;
};

struct acpi_object_list {
    u32 count;
    union acpi_object *pointer;
};
#define ACPI_NO_BUFFER 0
#define ACPI_ALLOCATE_BUFFER ((acpi_size)-1)
#define ACPI_ALLOCATE_LOCAL_BUFFER ((acpi_size)-2)
struct acpi_buffer {
    acpi_size length;
    void *pointer;
};
typedef void (*acpi_notify_handler)(acpi_handle handle, u32 value, void *context);
#endif
