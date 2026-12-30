/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/ioport.h>
#include <linux/printk.h>
#include <linux/property.h>
#include <linux/string.h>
#include "i2c-core.h"

struct i2c_acpi_lookup {
    acpi_handle device_handle, adapter_handle;
    struct i2c_board_info *info;
    int index, n;
    u32 speed;
    int status;
};

bool i2c_acpi_get_i2c_resource(struct acpi_resource *res, struct acpi_resource_i2c_serialbus **sb)
{
    if (res->type != ACPI_RESOURCE_TYPE_SERIAL_BUS ||
        res->data.common_serial_bus.type != ACPI_RESOURCE_SERIAL_TYPE_I2C) return false;
    *sb = &res->data.i2c_serial_bus;
    return true;
}
EXPORT_SYMBOL_GPL(i2c_acpi_get_i2c_resource);

static acpi_status i2c_acpi_fill_info(struct acpi_resource *res, void *data)
{
    struct i2c_acpi_lookup *lookup = data;
    struct acpi_resource_i2c_serialbus *sb;
    if (!i2c_acpi_get_i2c_resource(res, &sb)) return AE_OK;
    int index = lookup->n++;
    if (!lookup->info || (lookup->index >= 0 && index != lookup->index)) return AE_OK;
    if (!sb->resource_source.string_ptr ||
        ACPI_FAILURE(acpi_get_handle(lookup->device_handle, sb->resource_source.string_ptr,
                                     &lookup->adapter_handle))) return AE_OK;
    lookup->info->addr = sb->slave_address;
    if (sb->access_mode == ACPI_I2C_10BIT_MODE) lookup->info->flags |= I2C_CLIENT_TEN;
    lookup->speed = sb->connection_speed;
    lookup->status = 0;
    return AE_CTRL_TERMINATE;
}

int i2c_acpi_client_count(struct acpi_device *adev)
{
    if (!adev) return -ENODEV;
    struct i2c_acpi_lookup lookup = { 0 };
    acpi_status status = acpi_walk_resources(adev->handle, METHOD_NAME__CRS, i2c_acpi_fill_info, &lookup);
    return ACPI_FAILURE(status) && status != AE_NOT_FOUND ? -EIO : lookup.n;
}
EXPORT_SYMBOL_GPL(i2c_acpi_client_count);

static int i2c_acpi_do_lookup(struct acpi_device *adev, struct i2c_acpi_lookup *lookup)
{
    if (!adev || !acpi_device_is_present(adev) || adev->device_type != ACPI_BUS_TYPE_DEVICE)
        return -ENODEV;
    lookup->device_handle = adev->handle;
    lookup->status = -ENOENT;
    acpi_status status = acpi_walk_resources(adev->handle, METHOD_NAME__CRS, i2c_acpi_fill_info, lookup);
    if (ACPI_FAILURE(status)) return status == AE_NOT_FOUND ? -ENOENT : -EIO;
    return lookup->status;
}

struct i2c_acpi_scan {
    acpi_handle handle;
    struct i2c_adapter *adapter;
    u32 speed;
};

static int i2c_acpi_add_device(struct device *dev, void *data)
{
    struct acpi_device *adev = to_acpi_device(dev);
    struct i2c_acpi_scan *scan = data;
    if (scan->adapter && acpi_device_enumerated(adev)) return 0;
    struct i2c_board_info info = { 0 };
    struct i2c_acpi_lookup lookup = { .info = &info, .index = -1 };
    if (i2c_acpi_do_lookup(adev, &lookup) || lookup.adapter_handle != scan->handle) return 0;
    if (!scan->adapter) {
        if (lookup.speed && (!scan->speed || lookup.speed < scan->speed)) scan->speed = lookup.speed;
        return 0;
    }
    info.fwnode = acpi_fwnode_handle(adev);
    acpi_set_modalias(adev, acpi_dev_name(adev), info.type, sizeof(info.type));
    struct i2c_client *client = i2c_new_client_device(scan->adapter, &info);
    if (IS_ERR(client))
        pr_warn("i2c-%d: failed to register %s at 0x%x (%ld)\n", scan->adapter->nr,
                info.type, info.addr, PTR_ERR(client));
    return 0;
}

/** @brief Enumerate devices referencing this adapter even outside its ACPI subtree. */
void i2c_acpi_register_devices(struct i2c_adapter *adap)
{
    struct i2c_acpi_scan scan = { .adapter = adap, .handle = ACPI_HANDLE(&adap->dev) };
    if (scan.handle) bus_for_each_dev(&acpi_bus_type, NULL, &scan, i2c_acpi_add_device);
}

/** @brief Report the slowest nonzero connection speed declared on this bus. */
u32 i2c_acpi_find_bus_speed(struct device *dev)
{
    struct i2c_acpi_scan scan = { .handle = ACPI_HANDLE(dev) };
    if (scan.handle) bus_for_each_dev(&acpi_bus_type, NULL, &scan, i2c_acpi_add_device);
    return scan.speed;
}
EXPORT_SYMBOL_GPL(i2c_acpi_find_bus_speed);

static int i2c_acpi_match_adapter(struct device *dev, const void *data)
{
    return i2c_verify_adapter(dev) && ACPI_HANDLE(dev) == data;
}

struct i2c_adapter *i2c_acpi_find_adapter_by_handle(acpi_handle handle)
{
    if (!handle) return NULL;
    struct device *dev = bus_find_device(&i2c_bus_type, NULL, handle, i2c_acpi_match_adapter);
    return i2c_verify_adapter(dev);
}
EXPORT_SYMBOL_GPL(i2c_acpi_find_adapter_by_handle);

struct i2c_client *i2c_acpi_new_device_by_fwnode(struct fwnode_handle *fwnode, int index,
                                                 struct i2c_board_info *info)
{
    if (index < 0 || !info) return ERR_PTR(-EINVAL);
    struct i2c_acpi_lookup lookup = { .info = info, .index = index };
    int ret = i2c_acpi_do_lookup(to_acpi_device_node(fwnode), &lookup);
    if (ret) return ERR_PTR(ret);
    struct i2c_adapter *adap = i2c_acpi_find_adapter_by_handle(lookup.adapter_handle);
    if (!adap) return ERR_PTR(-EPROBE_DEFER);
    struct i2c_client *client = i2c_new_client_device(adap, info);
    put_device(&adap->dev);
    return client;
}
EXPORT_SYMBOL_GPL(i2c_acpi_new_device_by_fwnode);

int i2c_acpi_get_irq(struct i2c_client *client, bool *wake_capable)
{
    struct acpi_device *adev = ACPI_COMPANION(&client->dev);
    if (!adev) return -ENODEV;
    struct resource res = { 0 };
    int ret = acpi_irq_get(adev->handle, 0, &res);
    if (ret == -ENOENT) return acpi_dev_gpio_irq_wake_get(adev, 0, wake_capable);
    if (ret) return ret;
    if (wake_capable) *wake_capable = !!(res.flags & IORESOURCE_IRQ_WAKECAPABLE);
    return res.start;
}

bool i2c_acpi_waive_d0_probe(struct device *dev)
{
    struct acpi_device *adev = ACPI_COMPANION(dev);
    return adev && (to_i2c_driver(dev->driver)->flags & I2C_DRV_ACPI_WAIVE_D0_PROBE) &&
           adev->power.state <= adev->power.state_for_enumeration;
}
EXPORT_SYMBOL_GPL(i2c_acpi_waive_d0_probe);

#ifdef CONFIG_ACPI_I2C_OPREGION
#include <linux/unaligned.h>

struct i2c_acpi_handler_data {
    struct acpi_connection_info info;
    struct i2c_adapter *adapter;
};

struct gsb_buffer {
    u8 status, len;
    u8 data[];
};

static int acpi_gsb_i2c_bytes(struct i2c_adapter *adap, u16 addr, u16 flags, u8 cmd, bool read,
                               u8 *buf, u8 len)
{
    u8 tx[256] = { cmd };
    struct i2c_msg msgs[] = {
        { .addr = addr, .flags = flags, .buf = tx, .len = 1 },
        { .addr = addr, .flags = flags | I2C_M_RD, .buf = buf, .len = len },
    };
    if (!read) {
        memcpy(tx + 1, buf, len);
        msgs[0].len += len;
    }
    int count = read ? 2 : 1;
    int ret = i2c_transfer(adap, msgs, count);
    return ret < 0 ? ret : ret == count ? 0 : -EIO;
}

static acpi_status i2c_acpi_space_handler(u32 function, acpi_physical_address command, u32 bits,
                                           u64 *value, void *context, void *region)
{
    (void)bits;
    (void)region;
    struct i2c_acpi_handler_data *handler = context;
    struct acpi_connection_info *info = &handler->info;
    struct acpi_resource *resource;
    acpi_status ret = acpi_buffer_to_resource(info->connection, info->length, &resource);
    if (ACPI_FAILURE(ret)) return ret;
    struct acpi_resource_i2c_serialbus *sb;
    if (!value || !i2c_acpi_get_i2c_resource(resource, &sb)) {
        ACPI_FREE(resource);
        return AE_BAD_PARAMETER;
    }
    u16 addr = sb->slave_address;
    u16 flags = sb->access_mode == ACPI_I2C_10BIT_MODE ? I2C_CLIENT_TEN : 0;
    ACPI_FREE(resource);
    bool read = (function & ACPI_IO_MASK) == ACPI_READ;
    struct gsb_buffer *gsb = (void *)value;
    union i2c_smbus_data data = { 0 };
    int protocol;
    switch (function >> 16) {
    case ACPI_GSB_ACCESS_ATTRIB_SEND_RCV:
        protocol = I2C_SMBUS_BYTE;
        if (!read) command = gsb->data[0];
        break;
    case ACPI_GSB_ACCESS_ATTRIB_BYTE:
        protocol = I2C_SMBUS_BYTE_DATA;
        if (!read) data.byte = gsb->data[0];
        break;
    case ACPI_GSB_ACCESS_ATTRIB_WORD:
        protocol = I2C_SMBUS_WORD_DATA;
        if (!read) data.word = get_unaligned_le16(gsb->data);
        break;
    case ACPI_GSB_ACCESS_ATTRIB_BLOCK:
        protocol = I2C_SMBUS_BLOCK_DATA;
        if (!read) {
            data.block[0] = gsb->len > I2C_SMBUS_BLOCK_MAX ? I2C_SMBUS_BLOCK_MAX : gsb->len;
            memcpy(data.block + 1, gsb->data, data.block[0]);
        }
        break;
    case ACPI_GSB_ACCESS_ATTRIB_MULTIBYTE:
        gsb->status = acpi_gsb_i2c_bytes(handler->adapter, addr, flags, command, read,
                                         gsb->data, info->access_length);
        return AE_OK;
    default:
        return AE_BAD_PARAMETER;
    }
    int status = i2c_smbus_xfer(handler->adapter, addr, flags, read ? I2C_SMBUS_READ : I2C_SMBUS_WRITE,
                                 command, protocol, &data);
    if (!status && read) {
        if (protocol == I2C_SMBUS_BLOCK_DATA) {
            if (data.block[0] > I2C_SMBUS_BLOCK_MAX) status = -EPROTO;
            else {
                gsb->len = data.block[0];
                memcpy(gsb->data, data.block + 1, gsb->len);
            }
        } else if (protocol == I2C_SMBUS_WORD_DATA) {
            put_unaligned_le16(data.word, gsb->data);
        } else {
            gsb->data[0] = data.byte;
        }
    }
    gsb->status = status;
    return AE_OK;
}

/* A controller node can host several independent ACPI consumers. */
static void i2c_acpi_data_handler(acpi_handle handle, void *data)
{
    (void)handle;
    (void)data;
}

int i2c_acpi_install_space_handler(struct i2c_adapter *adap)
{
    acpi_handle handle = adap->dev.parent ? ACPI_HANDLE(adap->dev.parent) : NULL;
    if (!handle) return -ENODEV;
    struct i2c_acpi_handler_data *data = kzalloc(sizeof(*data), GFP_KERNEL);
    if (!data) return -ENOMEM;
    data->adapter = adap;
    int ret = ACPI_SUCCESS(acpi_attach_data(handle, i2c_acpi_data_handler, data)) ? 0 : -ENODEV;
    if (!ret && ACPI_FAILURE(acpi_install_address_space_handler(handle, ACPI_ADR_SPACE_GSBUS,
                                              i2c_acpi_space_handler, NULL, data))) {
        acpi_detach_data(handle, i2c_acpi_data_handler);
        ret = -ENODEV;
    }
    if (ret) kfree(data);
    return ret;
}

void i2c_acpi_remove_space_handler(struct i2c_adapter *adap)
{
    acpi_handle handle = adap->dev.parent ? ACPI_HANDLE(adap->dev.parent) : NULL;
    struct i2c_acpi_handler_data *data;
    if (!handle || ACPI_FAILURE(acpi_get_data(handle, i2c_acpi_data_handler, (void **)&data)) ||
        data->adapter != adap)
        return;
    acpi_status status = acpi_remove_address_space_handler(handle, ACPI_ADR_SPACE_GSBUS,
                                                            i2c_acpi_space_handler);
    if (ACPI_SUCCESS(status)) {
        acpi_detach_data(handle, i2c_acpi_data_handler);
        kfree(data);
    }
}
#endif
