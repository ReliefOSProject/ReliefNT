/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __ACRESTYP_H__
#define __ACRESTYP_H__
#include <acpi/actypes.h>

#define ACPI_RESOURCE_TYPE_IRQ 0
#define ACPI_RESOURCE_TYPE_DMA 1
#define ACPI_RESOURCE_TYPE_START_DEPENDENT 2
#define ACPI_RESOURCE_TYPE_END_DEPENDENT 3
#define ACPI_RESOURCE_TYPE_IO 4
#define ACPI_RESOURCE_TYPE_FIXED_IO 5
#define ACPI_RESOURCE_TYPE_VENDOR 6
#define ACPI_RESOURCE_TYPE_END_TAG 7
#define ACPI_RESOURCE_TYPE_MEMORY24 8
#define ACPI_RESOURCE_TYPE_MEMORY32 9
#define ACPI_RESOURCE_TYPE_FIXED_MEMORY32 10
#define ACPI_RESOURCE_TYPE_ADDRESS16 11
#define ACPI_RESOURCE_TYPE_ADDRESS32 12
#define ACPI_RESOURCE_TYPE_ADDRESS64 13
#define ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64 14
#define ACPI_RESOURCE_TYPE_EXTENDED_IRQ 15
#define ACPI_RESOURCE_TYPE_GENERIC_REGISTER 16
#define ACPI_RESOURCE_TYPE_GPIO 17
#define ACPI_RESOURCE_TYPE_FIXED_DMA 18
#define ACPI_RESOURCE_TYPE_SERIAL_BUS 19
#define ACPI_RESOURCE_TYPE_PIN_FUNCTION 20
#define ACPI_RESOURCE_TYPE_PIN_CONFIG 21
#define ACPI_RESOURCE_TYPE_PIN_GROUP 22
#define ACPI_RESOURCE_TYPE_PIN_GROUP_FUNCTION 23
#define ACPI_RESOURCE_TYPE_PIN_GROUP_CONFIG 24
#define ACPI_RESOURCE_TYPE_CLOCK_INPUT 25

#define ACPI_LEVEL_SENSITIVE 0
#define ACPI_EDGE_SENSITIVE 1
#define ACPI_ACTIVE_HIGH 0
#define ACPI_ACTIVE_LOW 1
#define ACPI_ACTIVE_BOTH 2
#define ACPI_EXCLUSIVE 0
#define ACPI_SHARED 1
#define ACPI_RESOURCE_PRODUCER 0
#define ACPI_RESOURCE_CONSUMER 1
#define ACPI_MEMORY_RANGE 0
#define ACPI_IO_RANGE 1
#define ACPI_BUS_NUMBER_RANGE 2
#define ACPI_READ_ONLY_MEMORY 0
#define ACPI_READ_WRITE_MEMORY 1
#define ACPI_NON_CACHEABLE_MEMORY 0
#define ACPI_CACHABLE_MEMORY 1
#define ACPI_WRITE_COMBINING_MEMORY 2
#define ACPI_PREFETCHABLE_MEMORY 3
#define ACPI_RESOURCE_GPIO_TYPE_INT 0
#define ACPI_RESOURCE_GPIO_TYPE_IO 1
#define ACPI_PIN_CONFIG_DEFAULT 0
#define ACPI_PIN_CONFIG_PULLUP 1
#define ACPI_PIN_CONFIG_PULLDOWN 2
#define ACPI_PIN_CONFIG_NOPULL 3
#define ACPI_IO_RESTRICT_NONE 0
#define ACPI_IO_RESTRICT_INPUT 1
#define ACPI_IO_RESTRICT_OUTPUT 2
#define ACPI_IO_RESTRICT_NONE_PRESERVE 3
#define ACPI_RESOURCE_SERIAL_TYPE_I2C 1
#define ACPI_RESOURCE_SERIAL_TYPE_SPI 2
#define ACPI_SPI_4WIRE_MODE 0
#define ACPI_SPI_3WIRE_MODE 1
#define ACPI_SPI_ACTIVE_LOW 0
#define ACPI_SPI_ACTIVE_HIGH 1
#define ACPI_SPI_FIRST_PHASE 0
#define ACPI_SPI_SECOND_PHASE 1
#define ACPI_SPI_START_LOW 0
#define ACPI_SPI_START_HIGH 1
#define ACPI_RESOURCE_SERIAL_TYPE_UART 3
#define ACPI_RESOURCE_SERIAL_TYPE_CSI2 4
#define ACPI_CONTROLLER_INITIATED 0
#define ACPI_DEVICE_INITIATED 1
#define ACPI_I2C_7BIT_MODE 0
#define ACPI_I2C_10BIT_MODE 1
#define METHOD_NAME__AEI "_AEI"
#define METHOD_NAME__CRS "_CRS"
#define METHOD_NAME__PRS "_PRS"
#define METHOD_NAME__DMA "_DMA"

#pragma pack(push, 1)
struct acpi_resource_source { u8 index; u16 string_length; char *string_ptr; };
struct acpi_resource_irq {
    u8 descriptor_length, triggering, polarity, shareable, wake_capable, interrupt_count;
    union { u8 interrupt; u8 interrupts[1]; };
};
struct acpi_resource_extended_irq {
    u8 producer_consumer, triggering, polarity, shareable, wake_capable, interrupt_count;
    struct acpi_resource_source resource_source;
    union { u32 interrupt; u32 interrupts[1]; };
};
struct acpi_resource_dma {
    u8 type, bus_master, transfer, channel_count;
    union { u8 channel; u8 channels[1]; };
};
struct acpi_resource_fixed_dma { u16 request_lines, channels; u8 width; };
struct acpi_resource_io { u8 io_decode, alignment, address_length; u16 minimum, maximum; };
struct acpi_resource_fixed_io { u16 address; u8 address_length; };
struct acpi_resource_memory24 { u8 write_protect; u16 minimum, maximum, alignment, address_length; };
struct acpi_resource_memory32 { u8 write_protect; u32 minimum, maximum, alignment, address_length; };
struct acpi_resource_fixed_memory32 { u8 write_protect; u32 address, address_length; };
struct acpi_memory_attribute { u8 write_protect, caching, range_type, translation; };
struct acpi_io_attribute { u8 range_type, translation, translation_type, reserved1; };
union acpi_resource_attribute { struct acpi_memory_attribute mem; struct acpi_io_attribute io; u8 type_specific; };
#define ACPI_RESOURCE_ADDRESS_COMMON \
    u8 resource_type, producer_consumer, decode, min_address_fixed, max_address_fixed; \
    union acpi_resource_attribute info
#define DECLARE_ACPI_ADDRESS(bits) \
    struct acpi_address##bits##_attribute { \
        u##bits granularity, minimum, maximum, translation_offset, address_length; \
    }; \
    struct acpi_resource_address##bits { \
        ACPI_RESOURCE_ADDRESS_COMMON; \
        struct acpi_address##bits##_attribute address; \
        struct acpi_resource_source resource_source; \
    }
DECLARE_ACPI_ADDRESS(16);
DECLARE_ACPI_ADDRESS(32);
DECLARE_ACPI_ADDRESS(64);
#undef DECLARE_ACPI_ADDRESS
struct acpi_resource_address { ACPI_RESOURCE_ADDRESS_COMMON; };
struct acpi_resource_extended_address64 {
    ACPI_RESOURCE_ADDRESS_COMMON;
    u8 revision_id;
    struct acpi_address64_attribute address;
    u64 type_specific;
};
struct acpi_resource_generic_register { u8 space_id, bit_width, bit_offset, access_size; u64 address; };
struct acpi_resource_gpio {
    u8 revision_id, connection_type, producer_consumer, pin_config, shareable;
    u8 wake_capable, io_restriction, triggering, polarity;
    u16 drive_strength, debounce_timeout, pin_table_length, vendor_length;
    struct acpi_resource_source resource_source;
    u16 *pin_table;
    u8 *vendor_data;
};
#define ACPI_RESOURCE_SERIAL_COMMON \
    u8 revision_id, type, producer_consumer, slave_mode, connection_sharing, type_revision_id; \
    u16 type_data_length, vendor_length; \
    struct acpi_resource_source resource_source; \
    u8 *vendor_data
struct acpi_resource_common_serialbus { ACPI_RESOURCE_SERIAL_COMMON; };
struct acpi_resource_i2c_serialbus {
    ACPI_RESOURCE_SERIAL_COMMON;
    u8 access_mode;
    u16 slave_address;
    u32 connection_speed;
};
struct acpi_resource_spi_serialbus {
    ACPI_RESOURCE_SERIAL_COMMON;
    u8 wire_mode, device_polarity, data_bit_length, clock_phase, clock_polarity;
    u16 device_selection;
    u32 connection_speed;
};
union acpi_resource_data {
    struct acpi_resource_irq irq;
    struct acpi_resource_dma dma;
    struct acpi_resource_fixed_dma fixed_dma;
    struct acpi_resource_io io;
    struct acpi_resource_fixed_io fixed_io;
    struct acpi_resource_memory24 memory24;
    struct acpi_resource_memory32 memory32;
    struct acpi_resource_fixed_memory32 fixed_memory32;
    struct acpi_resource_address address;
    struct acpi_resource_address16 address16;
    struct acpi_resource_address32 address32;
    struct acpi_resource_address64 address64;
    struct acpi_resource_extended_address64 ext_address64;
    struct acpi_resource_extended_irq extended_irq;
    struct acpi_resource_generic_register generic_reg;
    struct acpi_resource_gpio gpio;
    struct acpi_resource_common_serialbus common_serial_bus;
    struct acpi_resource_i2c_serialbus i2c_serial_bus;
    struct acpi_resource_spi_serialbus spi_serial_bus;
};
struct acpi_resource {
    u32 type, length;
    union acpi_resource_data data;
};
#pragma pack(pop)
typedef acpi_status (*acpi_walk_resource_callback)(struct acpi_resource *, void *);
acpi_status acpi_buffer_to_resource(u8 *aml, u16 length, struct acpi_resource **out);
acpi_status acpi_walk_resources(acpi_handle, char *, acpi_walk_resource_callback, void *);
acpi_status acpi_resource_to_address64(struct acpi_resource *, struct acpi_resource_address64 *);
#endif
