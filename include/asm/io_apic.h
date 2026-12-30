/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_IO_APIC_H
#define _ASM_X86_IO_APIC_H
#include <asm/irqdomain.h>
#include <asm/hw_irq.h>

#define IOAPIC_MAP_ALLOC 0x1
#define IOAPIC_MAP_CHECK 0x2
#define IO_APIC_DEFAULT_PHYS_BASE 0xfec00000
#define MAX_IO_APICS 128

struct IO_APIC_route_entry {
    union {
        struct {
            u64 vector:8, delivery_mode:3, dest_mode_logical:1, delivery_status:1,
                active_low:1, irr:1, is_level:1, masked:1, reserved:32,
                virt_destid_8_14:7, destid_0_7:8;
        };
        struct { u32 w1, w2; };
        u64 entry;
    };
};
struct mp_ioapic_gsi { u32 gsi_base, gsi_end; };

extern int nr_ioapics;
extern u32 gsi_top;
int mp_register_ioapic(int id, u32 address, u32 gsi_base, struct ioapic_domain_cfg *cfg);
int mp_find_ioapic(u32 gsi);
int mp_find_ioapic_pin(int ioapic, u32 gsi);
int mp_map_gsi_to_irq(u32 gsi, unsigned int flags, struct irq_alloc_info *info);
void mp_unmap_irq(int irq);
void mp_override_legacy_irq(u8 bus_irq, u8 polarity, u8 trigger, u32 gsi);
int acpi_get_override_irq(u32 gsi, int *trigger, int *polarity);
void io_apic_init_mappings(void);
void setup_IO_APIC(void);
#endif
