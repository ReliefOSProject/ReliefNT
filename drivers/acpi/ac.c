/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/string.h>

struct acpi_ac {
    struct acpi_device *device;
    struct power_supply *charger;
    struct power_supply_desc charger_desc;
    unsigned long long state;
};

static const enum power_supply_property ac_props[] = { POWER_SUPPLY_PROP_ONLINE };

static int acpi_ac_get_state(struct acpi_ac *ac)
{
    unsigned long long state;
    if (ACPI_FAILURE(acpi_evaluate_integer(ac->device->handle, "_PSR", NULL, &state)))
        return -ENODEV;
    ac->state = state;
    return 0;
}

static int acpi_ac_get_property(struct power_supply *psy, enum power_supply_property prop,
                                union power_supply_propval *val)
{
    struct acpi_ac *ac = power_supply_get_drvdata(psy);
    if (prop != POWER_SUPPLY_PROP_ONLINE) return -EINVAL;
    int rc = acpi_ac_get_state(ac);
    if (!rc) val->intval = ac->state;
    return rc;
}

static void acpi_ac_notify(acpi_handle handle, u32 event, void *context)
{
    (void)handle;
    struct acpi_ac *ac = context;
    if (event == 0x80 || event == 0 || event == 1 || event == 3) {
        acpi_ac_get_state(ac);
        power_supply_changed(ac->charger);
    }
}

static int acpi_ac_probe(struct platform_device *pdev)
{
    struct acpi_device *adev = ACPI_COMPANION(&pdev->dev);
    if (!adev) return -ENODEV;
    struct acpi_ac *ac = devm_kzalloc(&pdev->dev, sizeof(*ac), GFP_KERNEL);
    if (!ac) return -ENOMEM;
    ac->device = adev;
    strscpy(acpi_device_name(adev), "AC Adapter");
    strscpy(acpi_device_class(adev), "ac_adapter");
    int rc = acpi_ac_get_state(ac);
    if (rc) return rc;
    ac->charger_desc = (struct power_supply_desc) {
        .name = acpi_device_bid(adev),
        .type = POWER_SUPPLY_TYPE_MAINS,
        .properties = ac_props,
        .num_properties = sizeof(ac_props) / sizeof(ac_props[0]),
        .get_property = acpi_ac_get_property,
    };
    struct power_supply_config cfg = { .drv_data = ac, .fwnode = dev_fwnode(&pdev->dev) };
    ac->charger = devm_power_supply_register(&pdev->dev, &ac->charger_desc, &cfg);
    if (IS_ERR(ac->charger)) return PTR_ERR(ac->charger);
    platform_set_drvdata(pdev, ac);
    return acpi_dev_install_notify_handler(adev, ACPI_ALL_NOTIFY, acpi_ac_notify, ac);
}

static void acpi_ac_remove(struct platform_device *pdev)
{
    struct acpi_ac *ac = platform_get_drvdata(pdev);
    acpi_dev_remove_notify_handler(ac->device, ACPI_ALL_NOTIFY, acpi_ac_notify);
}

static const struct acpi_device_id ac_device_ids[] = {
    { .id = "ACPI0003" }, {}
};
MODULE_DEVICE_TABLE(acpi, ac_device_ids);
static struct platform_driver acpi_ac_driver = {
    .driver = { .name = "ac", .acpi_match_table = ac_device_ids },
    .probe = acpi_ac_probe,
    .remove = acpi_ac_remove,
};
module_platform_driver(acpi_ac_driver);
