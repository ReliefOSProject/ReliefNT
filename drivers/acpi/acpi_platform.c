/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <acpi/uacpi.h>
#include "internal.h"

static const struct acpi_device_id forbidden_id_list[] = {
    { .id = "ACPI0009" }, { .id = "ACPI000A" }, { .id = "PNP0000" },
    { .id = "PNP0100" }, { .id = "PNP0200" }, {}
};

static int platform_resource_filter(struct acpi_resource *res, void *data)
{
    (void)data;
    /* Serial bus children are instantiated by the controller, independently
     * of whether the controller has bound at the time of namespace scan. */
    if (res->type == ACPI_RESOURCE_TYPE_SERIAL_BUS) return -ENXIO;
    return 0;
}

struct platform_device *acpi_create_platform_device(struct acpi_device *adev,
                                                     const struct property_entry *properties)
{
    if (!acpi_device_is_present(adev) || adev->physical_node_count) return NULL;
    if (!acpi_match_device_ids(adev, forbidden_id_list)) return ERR_PTR(-EINVAL);
    LIST_HEAD(resources);
    int count = acpi_dev_get_resources(adev, &resources, platform_resource_filter, NULL);
    if (count < 0) return NULL;
    struct platform_device_info info = {
        .parent = acpi_get_first_physical_node(acpi_dev_parent(adev)),
        .name = acpi_dev_name(adev),
        .id = PLATFORM_DEVID_NONE,
        .fwnode = acpi_fwnode_handle(adev),
        .dma_mask = UINT32_MAX,
        .properties = properties,
    };
    struct resource *res = NULL;
    if (count > 0) {
        res = kcalloc(count, sizeof(*res), GFP_KERNEL);
        if (!res) {
            acpi_dev_free_resource_list(&resources);
            return ERR_PTR(-ENOMEM);
        }
        struct resource_entry *e;
        resource_list_for_each_entry(e, &resources) {
            if (e->res->flags & (IORESOURCE_DISABLED | IORESOURCE_UNSET)) continue;
            res[info.num_res++] = *e->res;
        }
        info.res = res;
    }
    acpi_dev_free_resource_list(&resources);
    struct platform_device *pdev = platform_device_register_full(&info);
    kfree(res);
    return pdev;
}
EXPORT_SYMBOL_GPL(acpi_create_platform_device);

static int acpi_default_enumerate_device(struct device *dev, void *data)
{
    (void)data;
    struct acpi_device *adev = to_acpi_device(dev);
    if (dev->driver || !adev->pnp.type.hardware_id || adev->device_type != ACPI_BUS_TYPE_DEVICE ||
        adev->physical_node_count || !acpi_device_is_present(adev)) return 0;
    const char *id = acpi_device_hid(adev);
    /* PNP handles legacy system devices. Leave root bridges and embedded
     * controllers with the bus subsystems which already own their resources. */
    if (!strncmp(id, "PNP", 3) || !strcmp(id, "ACPI0007") || !strcmp(id, "ACPI0010"))
        return 0;
    struct platform_device *pdev = acpi_create_platform_device(adev, NULL);
    if (!IS_ERR_OR_NULL(pdev)) adev->pnp.type.platform_id = 1;
    return 0;
}

void acpi_default_enumeration(void)
{
    bus_for_each_dev(&acpi_bus_type, NULL, NULL, acpi_default_enumerate_device);
}
