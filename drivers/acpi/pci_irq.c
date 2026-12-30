/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/pci.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <acpi/uacpi.h>
#include <uacpi/namespace.h>
#include <uacpi/utilities.h>
#include <uacpi/resources.h>
#include "internal.h"

/* Firmware pins are numbered from zero, PCI config space pins from one.
 * Keep a bus's resolved routes stable until its last device has gone. */
struct acpi_prt_entry {
    u32 gsi;
    u8 slot, pin, triggering, polarity;
};

struct acpi_pci_routing_table {
    struct list_head list;
    struct pci_bus *bus;
    uacpi_namespace_node *node;
    size_t count;
    struct acpi_prt_entry entries[];
};

static LIST_HEAD(acpi_prt_list);
static DEFINE_MUTEX(acpi_prt_lock);

static struct acpi_pci_routing_table *acpi_prt_find(struct pci_bus *bus)
{
    struct acpi_pci_routing_table *prt;
    list_for_each_entry(prt, &acpi_prt_list, list)
        if (prt->bus == bus) return prt;
    return NULL;
}

struct acpi_pci_search {
    struct pci_bus *bus;
    uacpi_namespace_node *node;
};

static bool acpi_pci_match(uacpi_namespace_node *node, const char *method, u64 value)
{
    uacpi_u64 result;
    uacpi_status rc = uacpi_eval_simple_integer(node, method, &result);
    return rc == UACPI_STATUS_NOT_FOUND ? value == 0 : rc == UACPI_STATUS_OK && result == value;
}

static uacpi_iteration_decision acpi_pci_find_bridge(void *arg, uacpi_namespace_node *node,
                                                       uacpi_u32 depth)
{
    struct acpi_pci_search *search = arg;
    struct pci_bus *bus = search->bus;
    (void)depth;
    if (pci_is_root_bus(bus)) {
        if (!acpi_pci_match(node, "_SEG", pci_domain_nr(bus)) ||
            !acpi_pci_match(node, "_BBN", bus->number))
            return UACPI_ITERATION_DECISION_CONTINUE;
    } else {
        unsigned int devfn = bus->self->devfn;
        uacpi_u64 addr;
        if (uacpi_eval_simple_integer(node, "_ADR", &addr) != UACPI_STATUS_OK ||
            addr != ((PCI_SLOT(devfn) << 16) | PCI_FUNC(devfn)))
            return UACPI_ITERATION_DECISION_CONTINUE;
    }
    search->node = node;
    return UACPI_ITERATION_DECISION_BREAK;
}

static bool acpi_pci_link_irq(uacpi_namespace_node *link, u32 index, struct acpi_prt_entry *entry)
{
    uacpi_resources *res;
    if (uacpi_get_current_resources(link, &res) != UACPI_STATUS_OK) return false;
    bool found = false;
    for (const uacpi_resource *r = res->entries; r->type != UACPI_RESOURCE_TYPE_END_TAG;
         r = UACPI_NEXT_RESOURCE(r)) {
        if (index--) continue;
        if (r->type == UACPI_RESOURCE_TYPE_IRQ && r->irq.num_irqs) {
            entry->gsi = r->irq.irqs[0];
            entry->triggering = r->irq.triggering;
            entry->polarity = r->irq.polarity;
            found = true;
        } else if (r->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && r->extended_irq.num_irqs) {
            entry->gsi = r->extended_irq.irqs[0];
            entry->triggering = r->extended_irq.triggering;
            entry->polarity = r->extended_irq.polarity;
            found = true;
        }
        break;
    }
    uacpi_free_resources(res);
    return found;
}

/** @brief Read bridge address windows and interrupt routes before PCI probe. */
void acpi_pci_add_bus(struct pci_bus *bus)
{
    if (!acpi_bus_initialized()) return;
    struct acpi_pci_search lookup = { .bus = bus };
    if (pci_is_root_bus(bus)) {
        static const char *const ids[] = { "PNP0A08", "PNP0A03", NULL };
        uacpi_find_devices_at(uacpi_namespace_root(), ids, acpi_pci_find_bridge, &lookup);
    } else {
        mutex_lock(&acpi_prt_lock);
        struct acpi_pci_routing_table *parent = acpi_prt_find(bus->parent);
        uacpi_namespace_node *node = parent ? parent->node : NULL;
        mutex_unlock(&acpi_prt_lock);
        if (node)
            uacpi_namespace_for_each_child(node, acpi_pci_find_bridge, NULL,
                                           UACPI_OBJECT_DEVICE_BIT, 1, &lookup);
    }
    if (!lookup.node) return;
    struct acpi_device *companion = acpi_fetch_acpi_dev(lookup.node);
    if (pci_is_root_bus(bus)) acpi_pci_root_resources(bus, companion);
    if (companion && !ACPI_COMPANION(bus->bridge))
        acpi_bind_one(bus->bridge, companion);
    uacpi_pci_routing_table *table = NULL;
    if (uacpi_get_pci_routing_table(lookup.node, &table) != UACPI_STATUS_OK) table = NULL;
    size_t count = table ? table->num_entries : 0;
    struct acpi_pci_routing_table *prt;
    if (count > (SIZE_MAX - sizeof(*prt)) / sizeof(*prt->entries)) goto out;
    prt = kzalloc(sizeof(*prt) + sizeof(*prt->entries) * count, GFP_KERNEL);
    if (!prt) goto out;
    prt->node = lookup.node;
    prt->bus = bus;
    for (size_t i = 0; i < count; ++i) {
        const uacpi_pci_routing_table_entry *item = &table->entries[i];
        if (item->pin > 3 || (item->address >> 16) > 31) continue;
        struct acpi_prt_entry *entry = &prt->entries[prt->count];
        entry->slot = item->address >> 16;
        entry->pin = item->pin + 1;
        entry->triggering = ACPI_LEVEL_SENSITIVE;
        entry->polarity = ACPI_ACTIVE_LOW;
        if (item->source) {
            if (!acpi_pci_link_irq(item->source, item->index, entry)) continue;
        } else {
            entry->gsi = item->index;
        }
        ++prt->count;
    }
    mutex_lock(&acpi_prt_lock);
    list_add_tail(&prt->list, &acpi_prt_list);
    mutex_unlock(&acpi_prt_lock);
out:
    if (table) uacpi_free_pci_routing_table(table);
}

/** @brief Detach interrupt routes after removing the PCI bus's children. */
void acpi_pci_remove_bus(struct pci_bus *bus)
{
    mutex_lock(&acpi_prt_lock);
    struct acpi_pci_routing_table *prt = acpi_prt_find(bus);
    if (prt) list_del(&prt->list);
    mutex_unlock(&acpi_prt_lock);
    kfree(prt);
}

static bool acpi_pci_irq_lookup(struct pci_dev *dev, struct acpi_prt_entry *entry)
{
    u8 pin = dev->pin;
    mutex_lock(&acpi_prt_lock);
    for (;;) {
        struct acpi_pci_routing_table *prt = acpi_prt_find(dev->bus);
        if (prt) {
            for (size_t i = 0; i < prt->count; ++i) {
                if (prt->entries[i].slot == PCI_SLOT(dev->devfn) && prt->entries[i].pin == pin) {
                    *entry = prt->entries[i];
                    mutex_unlock(&acpi_prt_lock);
                    return true;
                }
            }
        }
        if (pci_is_root_bus(dev->bus)) break;
        pin = pci_swizzle_interrupt_pin(dev, pin);
        dev = pci_upstream_bridge(dev);
    }
    mutex_unlock(&acpi_prt_lock);
    return false;
}

/** @brief Acquire one GSI mapping on a device's first enable. */
int acpi_pci_irq_enable(struct pci_dev *dev)
{
    struct acpi_prt_entry entry;
    if (!dev->pin || dev->irq_managed || !acpi_bus_initialized()) return 0;
    if (!acpi_pci_irq_lookup(dev, &entry)) {
        if (dev->class >> 8 == PCI_CLASS_STORAGE_IDE && !(dev->class & 5)) return 0;
        if (!dev->irq || dev->irq >= 16 || acpi_isa_irq_to_gsi(dev->irq, &entry.gsi)) return 0;
        entry.triggering = ACPI_LEVEL_SENSITIVE;
        entry.polarity = ACPI_ACTIVE_LOW;
    }
    int irq = acpi_register_gsi(&dev->dev, entry.gsi, entry.triggering, entry.polarity);
    if (irq < 0) return irq;
    dev->irq = irq;
    dev->irq_managed = true;
    return 0;
}

/** @brief Release the device's GSI reference when disabling the last user. */
void acpi_pci_irq_disable(struct pci_dev *dev)
{
    if (!dev->irq_managed) return;
    struct acpi_prt_entry entry;
    u8 line;
    if (pci_read_config_byte(dev, PCI_INTERRUPT_LINE, &line) || line == 0xff) line = 0;
    if (acpi_pci_irq_lookup(dev, &entry) || (line && !acpi_isa_irq_to_gsi(line, &entry.gsi)))
        acpi_unregister_gsi(entry.gsi);
    dev->irq_managed = false;
    if (!pci_dev_msi_enabled(dev)) dev->irq = line;
}
