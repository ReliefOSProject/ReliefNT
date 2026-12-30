/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/io_apic.h>
#include <linux/acpi.h>
#include <linux/errno.h>
#include <linux/export.h>

enum acpi_irq_model_id acpi_irq_model = ACPI_IRQ_MODEL_PIC;
EXPORT_SYMBOL_GPL(acpi_irq_model);

struct legacy_irq_override {
    u32 gsi;
    u8 polarity, trigger;
    bool valid;
};
static struct legacy_irq_override overrides[16];

void mp_override_legacy_irq(u8 bus_irq, u8 polarity, u8 trigger, u32 gsi)
{
    if (bus_irq >= 16 || polarity == 2 || trigger == 2) return;
    overrides[bus_irq] = (struct legacy_irq_override){
        .gsi = gsi, .polarity = polarity, .trigger = trigger, .valid = true,
    };
}

int acpi_isa_irq_to_gsi(unsigned int isa_irq, u32 *gsi)
{
    if (isa_irq >= 16 || !gsi) return -EINVAL;
    *gsi = overrides[isa_irq].valid ? overrides[isa_irq].gsi : isa_irq;
    for (int i = 0; i < 16; ++i)
        if (i != (int)isa_irq && overrides[i].valid && overrides[i].gsi == *gsi) return -ENODEV;
    return 0;
}
EXPORT_SYMBOL_GPL(acpi_isa_irq_to_gsi);

int acpi_get_override_irq(u32 gsi, int *trigger, int *polarity)
{
    for (int i = 0; i < 16; ++i) {
        const struct legacy_irq_override *iso = &overrides[i];
        if (!iso->valid || iso->gsi != gsi) continue;
        if (iso->trigger) *trigger = iso->trigger == 3;
        if (iso->polarity) *polarity = iso->polarity == 3;
        return 0;
    }
    return -ENOENT;
}

/** @brief Request a routable global system interrupt. Identical users share
 * one IRQ and every successful registration needs a matching unregister. */
int acpi_register_gsi(struct device *dev, u32 gsi, int triggering, int polarity)
{
    if ((triggering != ACPI_EDGE_SENSITIVE && triggering != ACPI_LEVEL_SENSITIVE) ||
        (polarity != ACPI_ACTIVE_HIGH && polarity != ACPI_ACTIVE_LOW)) return -EINVAL;
    if (acpi_irq_model == ACPI_IRQ_MODEL_PIC) return gsi < 16 ? (int)gsi : -ENODEV;
    struct irq_alloc_info info = {
        .type = X86_IRQ_ALLOC_TYPE_IOAPIC, .data = dev,
        .ioapic = { .node = -1, .valid = 1, .is_level = triggering == ACPI_LEVEL_SENSITIVE,
                    .active_low = polarity == ACPI_ACTIVE_LOW },
    };
    return mp_map_gsi_to_irq(gsi, IOAPIC_MAP_ALLOC, &info);
}
EXPORT_SYMBOL_GPL(acpi_register_gsi);

int acpi_gsi_to_irq(u32 gsi, unsigned int *irq)
{
    if (!irq) return -EINVAL;
    int mapped = acpi_irq_model == ACPI_IRQ_MODEL_PIC ?
                 (gsi < 16 ? (int)gsi : -ENODEV) : mp_map_gsi_to_irq(gsi, 0, NULL);
    if (mapped < 0) return mapped;
    *irq = mapped;
    return 0;
}
EXPORT_SYMBOL_GPL(acpi_gsi_to_irq);

void acpi_unregister_gsi(u32 gsi)
{
    unsigned int irq;
    if (acpi_irq_model == ACPI_IRQ_MODEL_IOAPIC && !acpi_gsi_to_irq(gsi, &irq))
        mp_unmap_irq(irq);
}
EXPORT_SYMBOL_GPL(acpi_unregister_gsi);
