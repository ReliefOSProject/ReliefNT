/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/uuid.h>
#include "i2c-hid.h"

struct i2c_hid_acpi {
    struct i2chid_ops ops;
    struct acpi_device *adev;
};

static const guid_t i2c_hid_guid = GUID_INIT(0x3cdff6f7, 0x4267, 0x4555,
                                             0xad, 0x05, 0xb3, 0x0a, 0x3d, 0x89, 0x38, 0xde);

static const struct acpi_device_id i2c_hid_acpi_blacklist[] = {
    { .id = "CHPN0001" }, { .id = "IDEA5002" }, {}
};

static int i2c_hid_acpi_get_descriptor(struct acpi_device *adev)
{
    if (!adev || !acpi_match_device_ids(adev, i2c_hid_acpi_blacklist))
        return -ENODEV;
    union acpi_object *obj = acpi_evaluate_dsm_typed(acpi_device_handle(adev), &i2c_hid_guid,
                                                       1, 1, NULL, ACPI_TYPE_INTEGER);
    if (!obj)
        return -ENODEV;
    int addr = obj->integer.value > UINT16_MAX ? -EINVAL : (int)obj->integer.value;
    ACPI_FREE(obj);
    return addr;
}

static void i2c_hid_acpi_shutdown_tail(struct i2chid_ops *ops)
{
    struct i2c_hid_acpi *acpi = container_of(ops, struct i2c_hid_acpi, ops);
    acpi_device_set_power(acpi->adev, ACPI_STATE_D3_COLD);
}

static int i2c_hid_acpi_probe(struct i2c_client *client)
{
    struct device *dev = &client->dev;
    struct acpi_device *adev = ACPI_COMPANION(dev);
    int addr = i2c_hid_acpi_get_descriptor(adev);
    if (addr < 0)
        return addr;
    struct i2c_hid_acpi *acpi = devm_kzalloc(dev, sizeof(*acpi), GFP_KERNEL);
    if (!acpi)
        return -ENOMEM;
    acpi->adev = adev;
    acpi->ops.shutdown_tail = i2c_hid_acpi_shutdown_tail;
    acpi_device_fix_up_power(adev);
    return i2c_hid_core_probe(client, &acpi->ops, addr, 0);
}

static const struct acpi_device_id i2c_hid_acpi_match[] = {
    { .id = "ACPI0C50" }, { .id = "PNP0C50" }, {}
};
MODULE_DEVICE_TABLE(acpi, i2c_hid_acpi_match);

static struct i2c_driver i2c_hid_acpi_driver = {
    .driver = {
        .name = "i2c_hid_acpi", .acpi_match_table = i2c_hid_acpi_match,
        .probe_type = PROBE_PREFER_ASYNCHRONOUS,
    },
    .probe = i2c_hid_acpi_probe,
    .remove = i2c_hid_core_remove,
    .shutdown = i2c_hid_core_shutdown,
};
module_i2c_driver(i2c_hid_acpi_driver);
