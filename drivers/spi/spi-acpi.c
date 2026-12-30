/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/device/class.h>
#include <linux/export.h>
#include <linux/ioport.h>
#include <linux/printk.h>
#include <linux/property.h>
#include "internals.h"

static int controller_match(struct device *dev, const void *handle)
{
    return dev->parent && ACPI_HANDLE(dev->parent) == handle;
}

static struct spi_controller *find_controller(acpi_handle handle)
{
    if (!handle) return NULL;
    struct device *dev = class_find_device(&spi_master_class, NULL, handle, controller_match);
    return dev ? container_of(dev, struct spi_controller, dev) : NULL;
}

struct spi_controller *acpi_spi_find_controller_by_adev(struct acpi_device *adev)
{
    return adev ? find_controller(adev->handle) : NULL;
}
EXPORT_SYMBOL_GPL(acpi_spi_find_controller_by_adev);

struct acpi_spi_lookup {
    struct acpi_device *adev;
    struct spi_controller *ctlr;
    int index, count;
    int error;
    u32 speed_hz, mode;
    u8 bpw, cs;
    bool count_only, put_controller;
};

static acpi_status spi_resource(struct acpi_resource *res, void *context)
{
    if (res->type != ACPI_RESOURCE_TYPE_SERIAL_BUS ||
        res->data.common_serial_bus.type != ACPI_RESOURCE_SERIAL_TYPE_SPI) return AE_OK;
    struct acpi_spi_lookup *lookup = context;
    int index = lookup->count++;
    if (lookup->count_only || (lookup->index >= 0 && index != lookup->index)) return AE_OK;
    struct acpi_resource_spi_serialbus *sb = &res->data.spi_serial_bus;
    acpi_handle handle;
    if (!sb->resource_source.string_ptr ||
        ACPI_FAILURE(acpi_get_handle(lookup->adev->handle, sb->resource_source.string_ptr, &handle)))
        return AE_OK;
    if (lookup->ctlr) {
        if (ACPI_HANDLE(lookup->ctlr->dev.parent) != handle) return AE_OK;
    } else {
        lookup->ctlr = find_controller(handle);
        if (!lookup->ctlr) {
            lookup->error = -EPROBE_DEFER;
            return AE_CTRL_TERMINATE;
        }
        lookup->put_controller = true;
    }
    struct spi_controller *ctlr = lookup->ctlr;
    int cs = sb->device_selection;
    if (ctlr->fw_translate_cs) cs = ctlr->fw_translate_cs(ctlr, cs);
    if (cs < 0 || cs >= ctlr->num_chipselect || !sb->connection_speed) {
        lookup->error = cs < 0 ? cs : -EINVAL;
        return AE_CTRL_TERMINATE;
    }
    lookup->cs = cs;
    lookup->speed_hz = sb->connection_speed;
    lookup->bpw = sb->data_bit_length;
    if (sb->clock_polarity == ACPI_SPI_START_HIGH) lookup->mode |= SPI_CPOL;
    if (sb->clock_phase == ACPI_SPI_SECOND_PHASE) lookup->mode |= SPI_CPHA;
    if (sb->device_polarity == ACPI_SPI_ACTIVE_HIGH) lookup->mode |= SPI_CS_HIGH;
    lookup->error = 0;
    return AE_CTRL_TERMINATE;
}

int acpi_spi_count_resources(struct acpi_device *adev)
{
    if (!adev) return -ENODEV;
    struct acpi_spi_lookup lookup = { .count_only = true };
    acpi_status status = acpi_walk_resources(adev->handle, METHOD_NAME__CRS, spi_resource, &lookup);
    return ACPI_FAILURE(status) && status != AE_NOT_FOUND ? -EIO : lookup.count;
}
EXPORT_SYMBOL_GPL(acpi_spi_count_resources);

/** @brief Resolve the selected SpiSerialBus connection and retain its controller. */
struct spi_device *acpi_spi_device_alloc(struct spi_controller *ctlr, struct acpi_device *adev,
                                          int index)
{
    if (!adev || index < -1 || (!ctlr && index < 0)) return ERR_PTR(-EINVAL);
    struct acpi_spi_lookup lookup = {
        .adev = adev, .ctlr = ctlr, .index = index, .error = -ENODEV,
    };
    acpi_status status = acpi_walk_resources(adev->handle, METHOD_NAME__CRS, spi_resource, &lookup);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) lookup.error = -EIO;
    struct spi_device *spi = lookup.error ? ERR_PTR(lookup.error) : spi_alloc_device(lookup.ctlr);
    if (lookup.put_controller) spi_controller_put(lookup.ctlr);
    if (IS_ERR(spi)) return spi;
    if (!spi) return ERR_PTR(-ENOMEM);
    spi_set_chipselect(spi, 0, lookup.cs);
    spi->mode |= lookup.mode;
    spi->bits_per_word = lookup.bpw;
    spi->max_speed_hz = lookup.speed_hz;
    ACPI_COMPANION_SET(&spi->dev, adev);
    struct resource irq = {0};
    spi->irq = acpi_irq_get(adev->handle, 0, &irq) ? -1 : (int)irq.start;
    return spi;
}
EXPORT_SYMBOL_GPL(acpi_spi_device_alloc);

static int register_spi_child(struct device *dev, void *data)
{
    struct acpi_device *adev = to_acpi_device(dev);
    if (!acpi_device_is_present(adev) || adev->device_type != ACPI_BUS_TYPE_DEVICE ||
        acpi_device_enumerated(adev)) return 0;
    struct spi_device *spi = acpi_spi_device_alloc(data, adev, -1);
    if (IS_ERR(spi)) return 0;
    acpi_set_modalias(adev, acpi_dev_name(adev), spi->modalias, sizeof(spi->modalias));
    if (spi->irq < 0) spi->irq = acpi_dev_gpio_irq_get(adev, 0);
    if (spi->irq < 0 && spi->irq != -EPROBE_DEFER) spi->irq = 0;
    acpi_device_set_enumerated(adev);
    int err = spi_add_device(spi);
    if (err) {
        acpi_device_clear_enumerated(adev);
        dev_warn(dev, "SPI registration failed (%d)\n", err);
        spi_dev_put(spi);
    }
    return 0;
}

void acpi_register_spi_devices(struct spi_controller *ctlr)
{
    if (ACPI_HANDLE(ctlr->dev.parent))
        bus_for_each_dev(&acpi_bus_type, NULL, ctlr, register_spi_child);
}
