/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CONFIG_ACPI 1
#define __KERNEL__ 1
#include "../../drivers/hid/i2c-hid/i2c-hid-acpi.c"

static struct acpi_device device;
static struct i2c_client client;
static struct i2c_hid_acpi context;
static const char *hardware_id = "ACPI0C50";
static u64 descriptor_address = 0x20;
static bool dsm_present = true;
static bool fail_allocation;
static unsigned int dsm_calls, fixups, probes, power_offs;

void set_primary_fwnode(struct device *dev, struct fwnode_handle *node)
{
    assert(dev == &client.dev);
    dev->fwnode = node;
}

struct fwnode_handle *__dev_fwnode(struct device *dev)
{
    assert(dev == &client.dev);
    return dev->fwnode;
}

struct acpi_device *to_acpi_device_node(const struct fwnode_handle *node)
{
    assert(!node || node == acpi_fwnode_handle(&device));
    return node ? &device : NULL;
}

int i2c_register_driver(struct module *owner, struct i2c_driver *driver)
{
    (void)owner;
    assert(driver == &i2c_hid_acpi_driver);
    return 0;
}

void i2c_del_driver(struct i2c_driver *driver) { assert(driver == &i2c_hid_acpi_driver); }
void i2c_hid_core_remove(struct i2c_client *i2c) { (void)i2c; abort(); }
void i2c_hid_core_shutdown(struct i2c_client *i2c) { (void)i2c; abort(); }

int acpi_match_device_ids(struct acpi_device *adev, const struct acpi_device_id *ids)
{
    assert(adev == &device);
    for (; ids->id[0]; ++ids)
        if (!strcmp((const char *)ids->id, hardware_id))
            return 0;
    return -ENOENT;
}

union acpi_object *acpi_evaluate_dsm_typed(acpi_handle handle, const guid_t *guid,
                                        u64 rev, u64 fn, union acpi_object *args,
                                        acpi_object_type type)
{
    static const guid_t expected = GUID_INIT(0x3cdff6f7, 0x4267, 0x4555,
                                             0xad, 0x05, 0xb3, 0x0a, 0x3d, 0x89, 0x38, 0xde);
    assert(handle == device.handle && !memcmp(guid, &expected, sizeof(expected)));
    assert(rev == 1 && fn == 1 && !args && type == ACPI_TYPE_INTEGER);
    ++dsm_calls;
    if (!dsm_present)
        return NULL;
    union acpi_object *object = malloc(sizeof(*object));
    assert(object);
    object->integer.type = ACPI_TYPE_INTEGER;
    object->integer.value = descriptor_address;
    return object;
}

void kernel_free(void *ptr) { free(ptr); }

void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags)
{
    assert(dev == &client.dev && size == sizeof(context) && (flags & __GFP_ZERO));
    if (fail_allocation)
        return NULL;
    memset(&context, 0, sizeof(context));
    return &context;
}

int acpi_device_fix_up_power(struct acpi_device *adev)
{
    assert(adev == &device);
    ++fixups;
    return 0;
}

int acpi_device_set_power(struct acpi_device *adev, int state)
{
    assert(adev == &device && state == ACPI_STATE_D3_COLD);
    ++power_offs;
    return 0;
}

int i2c_hid_core_probe(struct i2c_client *i2c, struct i2chid_ops *ops, u16 address, u32 quirks)
{
    assert(i2c == &client && ops == &context.ops && context.adev == &device);
    assert(address == descriptor_address && quirks == 0 && fixups == probes + 1);
    ++probes;
    return 0;
}

int main(void)
{
    assert(!i2c_hid_acpi_driver_init());
    device.handle = &device;
    assert(!acpi_match_device_ids(&device, i2c_hid_acpi_match));
    hardware_id = "PNP0C50";
    assert(!acpi_match_device_ids(&device, i2c_hid_acpi_match));
    hardware_id = "DELL0870";
    assert(acpi_match_device_ids(&device, i2c_hid_acpi_match) == -ENOENT);
    assert(i2c_hid_acpi_probe(&client) == -ENODEV && !dsm_calls);

    ACPI_COMPANION_SET(&client.dev, &device);
    hardware_id = "CHPN0001";
    assert(i2c_hid_acpi_probe(&client) == -ENODEV && !dsm_calls);
    hardware_id = "IDEA5002";
    assert(i2c_hid_acpi_probe(&client) == -ENODEV && !dsm_calls);

    hardware_id = "DELL0870";
    dsm_present = false;
    assert(i2c_hid_acpi_probe(&client) == -ENODEV && dsm_calls == 1);
    dsm_present = true;
    descriptor_address = 0x10000;
    assert(i2c_hid_acpi_probe(&client) == -EINVAL);
    descriptor_address = 0x20;
    fail_allocation = true;
    assert(i2c_hid_acpi_probe(&client) == -ENOMEM && !probes && !fixups);
    fail_allocation = false;
    assert(!i2c_hid_acpi_probe(&client) && probes == 1 && fixups == 1);
    context.ops.shutdown_tail(&context.ops);
    assert(power_offs == 1);
    i2c_hid_acpi_driver_exit();
    puts("ACPI HID IDs, blacklist, _DSM validation and shutdown passed");
}
