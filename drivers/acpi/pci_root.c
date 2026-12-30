/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/pci.h>
#include <acpi/uacpi.h>
#include "internal.h"

static int acpi_pci_root_filter(struct acpi_resource *res, void *data)
{
    (void)data;
    if (res->type < ACPI_RESOURCE_TYPE_ADDRESS16 ||
        res->type > ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64) return 1;
    struct acpi_resource_address *addr = &res->data.address;
    if (addr->producer_consumer != ACPI_RESOURCE_PRODUCER || addr->decode) return 1;
    if (addr->resource_type == ACPI_IO_RANGE) return 0;
    if (addr->resource_type != ACPI_MEMORY_RANGE) return 1;
    return addr->info.mem.range_type || addr->info.mem.translation ||
           addr->info.mem.write_protect != ACPI_READ_WRITE_MEMORY;
}

/** @brief Publish host bridge apertures from _CRS before allocating downstream BARs. */
int acpi_pci_root_resources(struct pci_bus *bus, struct acpi_device *adev)
{
    struct pci_host_bridge *bridge = pci_find_host_bridge(bus);
    if (!bridge || !adev) return -ENODEV;
    if (!list_empty(&bus->resources)) return 0;
    LIST_HEAD(windows);
    int count = acpi_dev_get_resources(adev, &windows, acpi_pci_root_filter, NULL);
    if (count < 0) return count;
    struct resource_entry *e, *next;
    int rc = -ENOSPC;
    resource_list_for_each_entry_safe(e, next, &windows) {
        e->res->name = dev_name(&bridge->dev);
        pci_bus_add_resource(bus, e->res, 0);
        if (list_empty(&bus->resources) ||
            list_entry(bus->resources.prev, struct pci_bus_resource, list)->res != e->res) {
            rc = -ENOMEM;
            break;
        }
        list_move_tail(&e->node, &bridge->windows);
        rc = 0;
    }
    acpi_dev_free_resource_list(&windows);
    return rc;
}
