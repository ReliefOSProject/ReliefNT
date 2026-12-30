/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/string.h>
#include <acpi/uacpi.h>
#include <uacpi/resources.h>
#include "internal.h"

static struct acpi_resource_source acpi_source(const uacpi_resource_source *source)
{
    return (struct acpi_resource_source) {
        .index = source->index, .string_length = source->length, .string_ptr = source->string,
    };
}

static void address_flags(struct acpi_resource_address *addr, const uacpi_resource_address_common *in)
{
    addr->resource_type = in->type;
    addr->producer_consumer = in->direction;
    addr->decode = in->decode_type;
    addr->min_address_fixed = in->fixed_min_address;
    addr->max_address_fixed = in->fixed_max_address;
    if (in->type == ACPI_MEMORY_RANGE) {
        const uacpi_memory_attribute *m = &in->attribute.memory;
        addr->info.mem = (struct acpi_memory_attribute) {
            m->write_status, m->caching, m->range_type, m->translation,
        };
    } else if (in->type == ACPI_IO_RANGE) {
        const uacpi_io_attribute *io = &in->attribute.io;
        addr->info.io = (struct acpi_io_attribute) {
            io->range_type, io->translation, io->translation_type, 0,
        };
    }
}

#define SET_ADDRESS(dst, src) do { \
    (dst).granularity = (src).granularity; \
    (dst).minimum = (src).minimum; \
    (dst).maximum = (src).maximum; \
    (dst).translation_offset = (src).translation_offset; \
    (dst).address_length = (src).address_length; \
} while (0)

#define ADDRESS_CASE(bits) \
    case UACPI_RESOURCE_TYPE_ADDRESS##bits: \
        res->type = ACPI_RESOURCE_TYPE_ADDRESS##bits; \
        address_flags(&d->address, &r->address##bits.common); \
        SET_ADDRESS(d->address##bits.address, r->address##bits); \
        d->address##bits.resource_source = acpi_source(&r->address##bits.source); \
        break

/* Strings, pin arrays and vendor data are borrowed until the walk callback
 * returns. Interrupt arrays follow their variable-length descriptor header. */
static bool acpi_convert_resource(const uacpi_resource *r, struct acpi_resource *res)
{
    union acpi_resource_data *d = &res->data;
    switch (r->type) {
    case UACPI_RESOURCE_TYPE_IRQ: {
        const uacpi_resource_irq *irq = &r->irq;
        res->type = ACPI_RESOURCE_TYPE_IRQ;
        d->irq.descriptor_length = irq->length_kind == UACPI_RESOURCE_LENGTH_KIND_ONE_LESS ? 2 : 3;
        d->irq.triggering = irq->triggering;
        d->irq.polarity = irq->polarity;
        d->irq.shareable = irq->sharing;
        d->irq.wake_capable = irq->wake_capability;
        d->irq.interrupt_count = irq->num_irqs;
        memcpy(d->irq.interrupts, irq->irqs, irq->num_irqs);
        break;
    }
    case UACPI_RESOURCE_TYPE_EXTENDED_IRQ: {
        const uacpi_resource_extended_irq *irq = &r->extended_irq;
        res->type = ACPI_RESOURCE_TYPE_EXTENDED_IRQ;
        d->extended_irq.producer_consumer = irq->direction;
        d->extended_irq.triggering = irq->triggering;
        d->extended_irq.polarity = irq->polarity;
        d->extended_irq.shareable = irq->sharing;
        d->extended_irq.wake_capable = irq->wake_capability;
        d->extended_irq.interrupt_count = irq->num_irqs;
        d->extended_irq.resource_source = acpi_source(&irq->source);
        memcpy(d->extended_irq.interrupts, irq->irqs, (size_t)irq->num_irqs * sizeof(u32));
        break;
    }
    case UACPI_RESOURCE_TYPE_DMA:
        res->type = ACPI_RESOURCE_TYPE_DMA;
        d->dma.type = r->dma.channel_speed;
        d->dma.bus_master = r->dma.bus_master_status;
        d->dma.transfer = r->dma.transfer_type;
        d->dma.channel_count = r->dma.num_channels;
        memcpy(d->dma.channels, r->dma.channels, r->dma.num_channels);
        break;
    case UACPI_RESOURCE_TYPE_FIXED_DMA:
        res->type = ACPI_RESOURCE_TYPE_FIXED_DMA;
        d->fixed_dma = (struct acpi_resource_fixed_dma) {
            r->fixed_dma.request_line, r->fixed_dma.channel, r->fixed_dma.transfer_width,
        };
        break;
    case UACPI_RESOURCE_TYPE_IO:
        res->type = ACPI_RESOURCE_TYPE_IO;
        d->io = (struct acpi_resource_io) {
            r->io.decode_type, r->io.alignment, r->io.length, r->io.minimum, r->io.maximum,
        };
        break;
    case UACPI_RESOURCE_TYPE_FIXED_IO:
        res->type = ACPI_RESOURCE_TYPE_FIXED_IO;
        d->fixed_io = (struct acpi_resource_fixed_io) { r->fixed_io.address, r->fixed_io.length };
        break;
    case UACPI_RESOURCE_TYPE_MEMORY24:
        res->type = ACPI_RESOURCE_TYPE_MEMORY24;
        d->memory24 = (struct acpi_resource_memory24) {
            r->memory24.write_status, r->memory24.minimum, r->memory24.maximum,
            r->memory24.alignment, r->memory24.length,
        };
        break;
    case UACPI_RESOURCE_TYPE_MEMORY32:
        res->type = ACPI_RESOURCE_TYPE_MEMORY32;
        d->memory32 = (struct acpi_resource_memory32) {
            r->memory32.write_status, r->memory32.minimum, r->memory32.maximum,
            r->memory32.alignment, r->memory32.length,
        };
        break;
    case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
        res->type = ACPI_RESOURCE_TYPE_FIXED_MEMORY32;
        d->fixed_memory32 = (struct acpi_resource_fixed_memory32) {
            r->fixed_memory32.write_status, r->fixed_memory32.address, r->fixed_memory32.length,
        };
        break;
    ADDRESS_CASE(16);
    ADDRESS_CASE(32);
    ADDRESS_CASE(64);
    case UACPI_RESOURCE_TYPE_ADDRESS64_EXTENDED:
        res->type = ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64;
        address_flags(&d->address, &r->address64_extended.common);
        d->ext_address64.revision_id = r->address64_extended.revision_id;
        SET_ADDRESS(d->ext_address64.address, r->address64_extended);
        d->ext_address64.type_specific = r->address64_extended.attributes;
        break;
    case UACPI_RESOURCE_TYPE_GENERIC_REGISTER:
        res->type = ACPI_RESOURCE_TYPE_GENERIC_REGISTER;
        d->generic_reg = (struct acpi_resource_generic_register) {
            r->generic_register.address_space_id, r->generic_register.bit_width,
            r->generic_register.bit_offset, r->generic_register.access_size, r->generic_register.address,
        };
        break;
    case UACPI_RESOURCE_TYPE_GPIO_CONNECTION: {
        const uacpi_resource_gpio_connection *g = &r->gpio_connection;
        res->type = ACPI_RESOURCE_TYPE_GPIO;
        d->gpio = (struct acpi_resource_gpio) {
            .revision_id = g->revision_id, .connection_type = g->type,
            .producer_consumer = g->direction, .pin_config = g->pull_configuration,
            .drive_strength = g->drive_strength, .debounce_timeout = g->debounce_timeout,
            .pin_table_length = g->pin_table_length, .vendor_length = g->vendor_data_length,
            .pin_table = g->pin_table, .vendor_data = g->vendor_data,
            .resource_source = acpi_source(&g->source),
        };
        if (g->type == ACPI_RESOURCE_GPIO_TYPE_INT) {
            d->gpio.triggering = g->intr.triggering;
            d->gpio.polarity = g->intr.polarity;
            d->gpio.shareable = g->intr.sharing;
            d->gpio.wake_capable = g->intr.wake_capability;
        } else {
            d->gpio.io_restriction = g->io.restriction;
            d->gpio.shareable = g->io.sharing;
        }
        break;
    }
    case UACPI_RESOURCE_TYPE_SERIAL_I2C_CONNECTION:
    case UACPI_RESOURCE_TYPE_SERIAL_SPI_CONNECTION:
    case UACPI_RESOURCE_TYPE_SERIAL_UART_CONNECTION:
    case UACPI_RESOURCE_TYPE_SERIAL_CSI2_CONNECTION: {
        const uacpi_resource_serial_bus_common *s = &r->serial_bus_common;
        res->type = ACPI_RESOURCE_TYPE_SERIAL_BUS;
        d->common_serial_bus = (struct acpi_resource_common_serialbus) {
            .revision_id = s->revision_id, .type = s->type, .producer_consumer = s->direction,
            .slave_mode = s->mode, .connection_sharing = s->sharing,
            .type_revision_id = s->type_revision_id, .type_data_length = s->type_data_length,
            .vendor_length = s->vendor_data_length, .vendor_data = s->vendor_data,
            .resource_source = acpi_source(&s->source),
        };
        if (s->type == ACPI_RESOURCE_SERIAL_TYPE_I2C) {
            d->i2c_serial_bus.access_mode = r->i2c_connection.addressing_mode;
            d->i2c_serial_bus.slave_address = r->i2c_connection.slave_address;
            d->i2c_serial_bus.connection_speed = r->i2c_connection.connection_speed;
        } else if (s->type == ACPI_RESOURCE_SERIAL_TYPE_SPI) {
            d->spi_serial_bus.wire_mode = r->spi_connection.wire_mode;
            d->spi_serial_bus.device_polarity = r->spi_connection.device_polarity;
            d->spi_serial_bus.data_bit_length = r->spi_connection.data_bit_length;
            d->spi_serial_bus.clock_phase = r->spi_connection.phase;
            d->spi_serial_bus.clock_polarity = r->spi_connection.polarity;
            d->spi_serial_bus.device_selection = r->spi_connection.device_selection;
            d->spi_serial_bus.connection_speed = r->spi_connection.connection_speed;
        }
        break;
    }
    default: return false;
    }
    return true;
}

static size_t acpi_resource_size(const uacpi_resource *r)
{
    size_t size = sizeof(struct acpi_resource);
    if (r->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ) size += r->extended_irq.num_irqs * sizeof(u32);
    if (r->type == UACPI_RESOURCE_TYPE_IRQ) size += r->irq.num_irqs;
    if (r->type == UACPI_RESOURCE_TYPE_DMA) size += r->dma.num_channels;
    return size;
}

/** @brief Decode one Connection descriptor into a single ACPI_FREE allocation. */
acpi_status acpi_buffer_to_resource(u8 *aml, u16 length, struct acpi_resource **out)
{
    if (!aml || !length || !out) return AE_BAD_PARAMETER;
    uacpi_data_view view = { .bytes = aml, .length = length };
    uacpi_resource *r;
    uacpi_status rc = uacpi_get_resource_from_buffer(view, &r);
    if (rc) return acpi_result(rc);
    size_t base = acpi_resource_size(r);
    struct acpi_resource *res = kzalloc(base + length + 1, GFP_KERNEL);
    acpi_status status = AE_NO_MEMORY;
    if (!res) goto done;
    status = AE_BAD_DATA;
    if (!acpi_convert_resource(r, res)) goto done;
    struct acpi_resource_source *source = NULL;
    u8 *cursor = (u8 *)res + base;
    u8 *end = cursor + length;
    union acpi_resource_data *d = &res->data;
    switch (res->type) {
    case ACPI_RESOURCE_TYPE_GPIO: {
        struct acpi_resource_gpio *gpio = &d->gpio;
        size_t pins = gpio->pin_table_length * sizeof(u16);
        if (pins + gpio->vendor_length > length) goto done;
        if (pins) memcpy(cursor, gpio->pin_table, pins);
        gpio->pin_table = (u16 *)cursor;
        cursor += pins;
        if (gpio->vendor_length) memcpy(cursor, gpio->vendor_data, gpio->vendor_length);
        gpio->vendor_data = gpio->vendor_length ? cursor : NULL;
        cursor += gpio->vendor_length;
        source = &gpio->resource_source;
        break;
    }
    case ACPI_RESOURCE_TYPE_SERIAL_BUS: {
        struct acpi_resource_common_serialbus *sb = &d->common_serial_bus;
        if (sb->vendor_length > length) goto done;
        if (sb->vendor_length) memcpy(cursor, sb->vendor_data, sb->vendor_length);
        sb->vendor_data = sb->vendor_length ? cursor : NULL;
        cursor += sb->vendor_length;
        source = &sb->resource_source;
        break;
    }
    case ACPI_RESOURCE_TYPE_ADDRESS16: source = &d->address16.resource_source; break;
    case ACPI_RESOURCE_TYPE_ADDRESS32: source = &d->address32.resource_source; break;
    case ACPI_RESOURCE_TYPE_ADDRESS64: source = &d->address64.resource_source; break;
    case ACPI_RESOURCE_TYPE_EXTENDED_IRQ: source = &d->extended_irq.resource_source; break;
    }
    if (source && source->string_ptr) {
        if (source->string_length > end - cursor) goto done;
        memcpy(cursor, source->string_ptr, source->string_length);
        source->string_ptr = (char *)cursor;
        cursor += source->string_length;
    }
    res->length = cursor - (u8 *)res;
    *out = res;
    status = AE_OK;
done:
    if (status != AE_OK) kfree(res);
    uacpi_free_resource(r);
    return status;
}
EXPORT_SYMBOL(acpi_buffer_to_resource);

/** @brief Walk an AML resource template in descriptor order. */
acpi_status acpi_walk_resources(acpi_handle handle, char *name, acpi_walk_resource_callback fn, void *data)
{
    if (!handle || !name || !fn) return AE_BAD_PARAMETER;
    uacpi_resources *resources;
    uacpi_status rc = uacpi_get_device_resources(handle, name, &resources);
    if (rc) return rc == UACPI_STATUS_NOT_FOUND ? AE_NOT_FOUND : AE_ERROR;
    acpi_status result = AE_OK;
    for (const uacpi_resource *r = resources->entries; r->type != UACPI_RESOURCE_TYPE_END_TAG;
         r = UACPI_NEXT_RESOURCE(r)) {
        size_t bytes = acpi_resource_size(r);
        struct acpi_resource *res = kzalloc(bytes, GFP_KERNEL);
        if (!res) { result = AE_NO_MEMORY; break; }
        res->length = bytes;
        if (acpi_convert_resource(r, res)) result = fn(res, data);
        kfree(res);
        if (result != AE_OK) break;
    }
    uacpi_free_resources(resources);
    return result == AE_CTRL_TERMINATE ? AE_OK : result;
}
EXPORT_SYMBOL(acpi_walk_resources);

acpi_status acpi_resource_to_address64(struct acpi_resource *ares, struct acpi_resource_address64 *out)
{
    if (!ares || !out) return AE_BAD_PARAMETER;
    union acpi_resource_data *d = &ares->data;
    if (ares->type == ACPI_RESOURCE_TYPE_ADDRESS64) {
        *out = d->address64;
        return AE_OK;
    }
    if (ares->type != ACPI_RESOURCE_TYPE_ADDRESS16 && ares->type != ACPI_RESOURCE_TYPE_ADDRESS32)
        return AE_BAD_PARAMETER;
    memcpy(out, &d->address, sizeof(d->address));
    if (ares->type == ACPI_RESOURCE_TYPE_ADDRESS16) {
        SET_ADDRESS(out->address, d->address16.address);
        out->resource_source = d->address16.resource_source;
    } else {
        SET_ADDRESS(out->address, d->address32.address);
        out->resource_source = d->address32.resource_source;
    }
    return AE_OK;
}
EXPORT_SYMBOL(acpi_resource_to_address64);

static bool acpi_range(struct resource *res, u64 start, u64 len, unsigned long flags)
{
    res->flags = flags;
    res->start = start;
    res->end = start + len - 1;
    if (!len || res->end < start) {
        res->flags |= IORESOURCE_DISABLED | IORESOURCE_UNSET;
        return false;
    }
    return true;
}

bool acpi_dev_resource_memory(struct acpi_resource *ares, struct resource *res)
{
    union acpi_resource_data *d = &ares->data;
    u64 start, size;
    u8 writable;
    switch (ares->type) {
    case ACPI_RESOURCE_TYPE_MEMORY24:
        start = d->memory24.minimum << 8;
        size = d->memory24.address_length << 8;
        writable = d->memory24.write_protect;
        break;
    case ACPI_RESOURCE_TYPE_MEMORY32:
        start = d->memory32.minimum;
        size = d->memory32.address_length;
        writable = d->memory32.write_protect;
        break;
    case ACPI_RESOURCE_TYPE_FIXED_MEMORY32:
        start = d->fixed_memory32.address;
        size = d->fixed_memory32.address_length;
        writable = d->fixed_memory32.write_protect;
        break;
    default: res->flags = 0; return false;
    }
    return acpi_range(res, start, size, IORESOURCE_MEM | (writable ? IORESOURCE_MEM_WRITEABLE : 0));
}
EXPORT_SYMBOL_GPL(acpi_dev_resource_memory);

bool acpi_dev_resource_io(struct acpi_resource *ares, struct resource *res)
{
    if (ares->type == ACPI_RESOURCE_TYPE_IO) {
        struct acpi_resource_io *io = &ares->data.io;
        return acpi_range(res, io->minimum, io->address_length,
                          IORESOURCE_IO | (io->io_decode ? IORESOURCE_IO_16BIT_ADDR : 0));
    }
    if (ares->type == ACPI_RESOURCE_TYPE_FIXED_IO) {
        struct acpi_resource_fixed_io *io = &ares->data.fixed_io;
        return acpi_range(res, io->address, io->address_length, IORESOURCE_IO | IORESOURCE_IO_FIXED);
    }
    res->flags = 0;
    return false;
}
EXPORT_SYMBOL_GPL(acpi_dev_resource_io);

static bool acpi_address_window(struct acpi_resource_address *addr,
                                const struct acpi_address64_attribute *range, struct resource_win *win)
{
    struct resource *res = &win->res;
    bool producer = addr->producer_consumer == ACPI_RESOURCE_PRODUCER;
    win->offset = producer ? range->translation_offset : 0;
    if (win->offset > UINT64_MAX - range->maximum || range->minimum > range->maximum) return false;
    res->start = range->minimum + win->offset;
    res->end = range->maximum + win->offset;
    switch (addr->resource_type) {
    case ACPI_IO_RANGE:
        res->flags = IORESOURCE_IO;
        if (range->granularity != 0xfff) res->flags |= IORESOURCE_IO_16BIT_ADDR;
        break;
    case ACPI_MEMORY_RANGE:
        res->flags = IORESOURCE_MEM;
        if (addr->info.mem.write_protect) res->flags |= IORESOURCE_MEM_WRITEABLE;
        if (addr->info.mem.caching == ACPI_PREFETCHABLE_MEMORY) res->flags |= IORESOURCE_PREFETCH;
        break;
    case ACPI_BUS_NUMBER_RANGE:
        res->flags = IORESOURCE_BUS;
        break;
    default: return false;
    }
    if (producer) res->flags |= IORESOURCE_WINDOW;
    if (!range->address_length || !resource_size(res)) {
        res->flags |= IORESOURCE_DISABLED | IORESOURCE_UNSET;
        return false;
    }
    return true;
}

bool acpi_dev_resource_address_space(struct acpi_resource *ares, struct resource_win *win)
{
    struct acpi_resource_address64 wide;
    if (acpi_resource_to_address64(ares, &wide)) return false;
    return acpi_address_window(&ares->data.address, &wide.address, win);
}
EXPORT_SYMBOL_GPL(acpi_dev_resource_address_space);

bool acpi_dev_resource_ext_address_space(struct acpi_resource *ares, struct resource_win *win)
{
    if (ares->type != ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64) return false;
    return acpi_address_window(&ares->data.address, &ares->data.ext_address64.address, win);
}
EXPORT_SYMBOL_GPL(acpi_dev_resource_ext_address_space);

unsigned int acpi_dev_get_irq_type(int trigger, int polarity)
{
    if (trigger == ACPI_EDGE_SENSITIVE) {
        if (polarity == ACPI_ACTIVE_BOTH) return IRQ_TYPE_EDGE_BOTH;
        if (polarity == ACPI_ACTIVE_LOW) return IRQ_TYPE_EDGE_FALLING;
        if (polarity == ACPI_ACTIVE_HIGH) return IRQ_TYPE_EDGE_RISING;
    } else {
        if (polarity == ACPI_ACTIVE_LOW) return IRQ_TYPE_LEVEL_LOW;
        if (polarity == ACPI_ACTIVE_HIGH) return IRQ_TYPE_LEVEL_HIGH;
    }
    return IRQ_TYPE_NONE;
}
EXPORT_SYMBOL_GPL(acpi_dev_get_irq_type);

unsigned long acpi_dev_irq_flags(u8 trigger, u8 polarity, u8 share, u8 wake)
{
    return IORESOURCE_IRQ | acpi_dev_get_irq_type(trigger, polarity) |
           (share ? IORESOURCE_IRQ_SHAREABLE : 0) | (wake ? IORESOURCE_IRQ_WAKECAPABLE : 0);
}
EXPORT_SYMBOL_GPL(acpi_dev_irq_flags);

struct acpi_irq_mapping {
    u32 gsi;
    int irq;
    u8 trigger, polarity;
};
static DEFINE_MUTEX(acpi_irq_lock);

static int acpi_irq_match(struct device *dev, void *res, void *key)
{
    (void)dev;
    struct acpi_irq_mapping *mapping = res;
    return mapping->gsi == *(u32 *)key;
}

static void acpi_irq_release(struct device *dev, void *res)
{
    (void)dev;
    struct acpi_irq_mapping *mapping = res;
    acpi_unregister_gsi(mapping->gsi);
}

/* Resource scans are repeatable. Hold a single mapping per firmware device
 * and GSI, independent of transient lists returned to the platform bus. */
static int acpi_map_gsi(struct acpi_device *adev, u32 gsi, u8 trigger, u8 polarity)
{
    if (!adev) return acpi_register_gsi(NULL, gsi, trigger, polarity);
    struct device *dev = &adev->dev;
    mutex_lock(&acpi_irq_lock);
    struct acpi_irq_mapping *mapping = devres_find(dev, acpi_irq_release, acpi_irq_match, &gsi);
    int irq;
    if (mapping) {
        irq = mapping->trigger == trigger && mapping->polarity == polarity ? mapping->irq : -EBUSY;
    } else {
        mapping = devres_alloc(acpi_irq_release, sizeof(*mapping), GFP_KERNEL);
        irq = mapping ? acpi_register_gsi(dev, gsi, trigger, polarity) : -ENOMEM;
        if (irq >= 0) {
            *mapping = (struct acpi_irq_mapping) {
                .gsi = gsi, .irq = irq, .trigger = trigger, .polarity = polarity,
            };
            devres_add(dev, mapping);
        } else if (mapping) {
            devres_free(mapping);
        }
    }
    mutex_unlock(&acpi_irq_lock);
    return irq;
}

static bool acpi_resource_irq(struct acpi_device *adev, struct acpi_resource *ares,
                              int index, struct resource *res)
{
    u32 gsi;
    u8 trigger, polarity, share, wake;
    if (ares->type == ACPI_RESOURCE_TYPE_IRQ) {
        struct acpi_resource_irq *irq = &ares->data.irq;
        if ((unsigned int)index >= irq->interrupt_count) return false;
        gsi = irq->interrupts[index];
        if (gsi < 16 && acpi_isa_irq_to_gsi(gsi, &gsi)) return false;
        trigger = irq->triggering;
        polarity = irq->polarity;
        share = irq->shareable;
        wake = irq->wake_capable;
    } else if (ares->type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        struct acpi_resource_extended_irq *irq = &ares->data.extended_irq;
        if ((unsigned int)index >= irq->interrupt_count) return false;
        if (irq->producer_consumer != ACPI_RESOURCE_CONSUMER || irq->resource_source.string_length) {
            res->flags = IORESOURCE_IRQ | IORESOURCE_DISABLED | IORESOURCE_UNSET;
            res->start = res->end = 0;
            return true;
        }
        gsi = irq->interrupts[index];
        trigger = irq->triggering;
        polarity = irq->polarity;
        share = irq->shareable;
        wake = irq->wake_capable;
    } else return false;
    int virq = acpi_map_gsi(adev, gsi, trigger, polarity);
    res->start = res->end = virq < 0 ? gsi : (u32)virq;
    res->flags = acpi_dev_irq_flags(trigger, polarity, share, wake);
    if (virq < 0) res->flags |= IORESOURCE_DISABLED | IORESOURCE_UNSET;
    return true;
}
bool acpi_dev_resource_interrupt(struct acpi_resource *ares, int index, struct resource *res)
{
    return acpi_resource_irq(NULL, ares, index, res);
}
EXPORT_SYMBOL_GPL(acpi_dev_resource_interrupt);

struct acpi_irq_context {
    struct acpi_device *adev;
    struct resource *res;
    unsigned int index;
    int ret;
};

static acpi_status acpi_get_nth_irq(struct acpi_resource *ares, void *data)
{
    struct acpi_irq_context *ctx = data;
    unsigned int count;
    if (ares->type == ACPI_RESOURCE_TYPE_IRQ) count = ares->data.irq.interrupt_count;
    else if (ares->type == ACPI_RESOURCE_TYPE_EXTENDED_IRQ) count = ares->data.extended_irq.interrupt_count;
    else return AE_OK;
    if (ctx->index >= count) {
        ctx->index -= count;
        return AE_OK;
    }
    if (acpi_resource_irq(ctx->adev, ares, ctx->index, ctx->res))
        ctx->ret = ctx->res->flags & (IORESOURCE_DISABLED | IORESOURCE_UNSET) ? -ENXIO : 0;
    return AE_CTRL_TERMINATE;
}

/** @brief Resolve a single IRQ resource without claiming the other lines. */
int acpi_irq_get(acpi_handle handle, unsigned int index, struct resource *res)
{
    struct acpi_irq_context ctx = {
        .adev = acpi_fetch_acpi_dev(handle), .index = index, .res = res, .ret = -ENOENT,
    };
    if (!ctx.adev || !res) return -EINVAL;
    acpi_status status = acpi_walk_resources(handle, METHOD_NAME__CRS, acpi_get_nth_irq, &ctx);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND) return -EIO;
    return ctx.ret;
}
EXPORT_SYMBOL_GPL(acpi_irq_get);

struct acpi_resource_context {
    struct acpi_device *adev;
    struct list_head *list;
    int (*preproc)(struct acpi_resource *, void *);
    void *data;
    int count;
    bool memory_only;
};

static acpi_status add_resource(struct acpi_resource_context *c, struct resource_win *win)
{
    if (c->memory_only && resource_type(&win->res) != IORESOURCE_MEM) return AE_OK;
    struct resource_entry *e = resource_list_create_entry(NULL, 0);
    if (!e) {
        c->count = -ENOMEM;
        return AE_NO_MEMORY;
    }
    *e->res = win->res;
    e->offset = win->offset;
    resource_list_add_tail(e, c->list);
    ++c->count;
    return AE_OK;
}

static acpi_status acpi_collect_resource(struct acpi_resource *ares, void *data)
{
    struct acpi_resource_context *c = data;
    if (c->preproc) {
        int rc = c->preproc(ares, c->data);
        if (rc > 0) return AE_OK;
        if (rc < 0) {
            c->count = rc;
            return AE_ERROR;
        }
    }
    struct resource_win win = {0};
    if (acpi_dev_resource_memory(ares, &win.res) || acpi_dev_resource_io(ares, &win.res) ||
        acpi_dev_resource_address_space(ares, &win) || acpi_dev_resource_ext_address_space(ares, &win))
        return add_resource(c, &win);
    if (c->memory_only) return AE_OK;
    for (int i = 0; acpi_resource_irq(c->adev, ares, i, &win.res); ++i) {
        acpi_status status = add_resource(c, &win);
        if (status) return status;
    }
    return AE_OK;
}

void acpi_dev_free_resource_list(struct list_head *list)
{
    resource_list_free(list);
}
EXPORT_SYMBOL_GPL(acpi_dev_free_resource_list);

static int collect_resources(struct acpi_device *adev, struct acpi_resource_context *context)
{
    if (!adev || !adev->handle || !context->list || !list_empty(context->list)) return -EINVAL;
    context->adev = adev;
    acpi_status status = acpi_walk_resources(adev->handle, METHOD_NAME__CRS, acpi_collect_resource, context);
    if (status == AE_NOT_FOUND) return 0;
    if (status == AE_OK) return context->count;
    resource_list_free(context->list);
    return context->count < 0 ? context->count : -EIO;
}

int acpi_dev_get_resources(struct acpi_device *adev, struct list_head *list,
                           int (*preproc)(struct acpi_resource *, void *), void *data)
{
    struct acpi_resource_context context = { .list = list, .preproc = preproc, .data = data };
    return collect_resources(adev, &context);
}
EXPORT_SYMBOL_GPL(acpi_dev_get_resources);

int acpi_dev_get_memory_resources(struct acpi_device *adev, struct list_head *list)
{
    struct acpi_resource_context context = { .list = list, .memory_only = true };
    return collect_resources(adev, &context);
}
EXPORT_SYMBOL_GPL(acpi_dev_get_memory_resources);
