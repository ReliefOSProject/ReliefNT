/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/io.h>
#include <uacpi/opregion.h>
#include "internal.h"

struct acpi_address_space {
    struct list_head list;
    uacpi_namespace_node *node;
    acpi_adr_space_type space;
    acpi_adr_space_handler handler;
    acpi_adr_space_setup setup;
    void *context;
    struct mutex connection_lock;
    bool busy;
};

static DEFINE_MUTEX(address_space_lock);
static LIST_HEAD(address_spaces);

static uacpi_status region_status(acpi_status status)
{
    switch (status) {
    case AE_OK: return UACPI_STATUS_OK;
    case AE_BAD_PARAMETER: return UACPI_STATUS_INVALID_ARGUMENT;
    case AE_NO_MEMORY: return UACPI_STATUS_OUT_OF_MEMORY;
    case AE_NOT_FOUND: return UACPI_STATUS_NOT_FOUND;
    case AE_SUPPORT:
    case AE_NOT_IMPLEMENTED: return UACPI_STATUS_UNIMPLEMENTED;
    default: return UACPI_STATUS_INTERNAL_ERROR;
    }
}

/* GPIO and GenericSerialBus handlers use a connection_info prefix in their
 * context. The AML descriptor is valid only while this field is accessed. */
static uacpi_status connection_access(struct acpi_address_space *space, uacpi_data_view connection,
                                      u8 access_len, u32 function, u64 address, u32 bits,
                                      u64 *value, void *region)
{
    struct acpi_connection_info *info = space->context;
    if (!info || connection.length > UINT16_MAX) return UACPI_STATUS_INVALID_ARGUMENT;
    mutex_lock(&space->connection_lock);
    info->connection = connection.bytes;
    info->length = connection.length;
    info->access_length = access_len;
    acpi_status status = space->handler(function, address, bits, value, info, region);
    info->connection = NULL;
    info->length = 0;
    info->access_length = 0;
    mutex_unlock(&space->connection_lock);
    return region_status(status);
}

static uacpi_status acpi_region_access(uacpi_region_op op, uacpi_handle data)
{
    switch (op) {
    case UACPI_REGION_OP_ATTACH: {
        uacpi_region_attach_data *r = data;
        struct acpi_address_space *s = r->handler_context;
        if (s->setup) return region_status(s->setup(r->region_node, ACPI_REGION_ACTIVATE,
                                                    s->context, &r->out_region_context));
        r->out_region_context = s->context;
        return UACPI_STATUS_OK;
    }
    case UACPI_REGION_OP_DETACH: {
        uacpi_region_detach_data *r = data;
        struct acpi_address_space *s = r->handler_context;
        if (!s->setup) return UACPI_STATUS_OK;
        return region_status(s->setup(r->region_node, ACPI_REGION_DEACTIVATE, s->context,
                                      &r->region_context));
    }
    case UACPI_REGION_OP_READ:
    case UACPI_REGION_OP_WRITE: {
        uacpi_region_rw_data *r = data;
        struct acpi_address_space *s = r->handler_context;
        u64 value = r->value;
        acpi_status status = s->handler(op == UACPI_REGION_OP_READ ? ACPI_READ : ACPI_WRITE,
                                        r->address, 8 * r->byte_width, &value, s->context,
                                        r->region_context);
        if (op == UACPI_REGION_OP_READ) r->value = value;
        return region_status(status);
    }
    case UACPI_REGION_OP_GPIO_READ:
    case UACPI_REGION_OP_GPIO_WRITE: {
        uacpi_region_gpio_rw_data *r = data;
        /* ACPICA indexes GPIO values from the start of the connection.
         * uACPI exchanges a right-aligned field with the interpreter. */
        if (r->pin_offset >= 64 || r->num_pins > 64 - r->pin_offset)
            return UACPI_STATUS_INVALID_ARGUMENT;
        u32 function = op == UACPI_REGION_OP_GPIO_READ ? ACPI_READ : ACPI_WRITE;
        u64 value = function == ACPI_WRITE ? r->value << r->pin_offset : 0;
        uacpi_status ret = connection_access(r->handler_context, r->connection, 0, function,
                                              r->pin_offset, r->num_pins, &value, r->region_context);
        if (function == ACPI_READ) r->value = value >> r->pin_offset;
        return ret;
    }
    case UACPI_REGION_OP_SERIAL_READ:
    case UACPI_REGION_OP_SERIAL_WRITE: {
        uacpi_region_serial_rw_data *r = data;
        u32 function = (u32)r->access_attribute << 16;
        if (op == UACPI_REGION_OP_SERIAL_WRITE) function |= ACPI_WRITE;
        /* The firmware's result may be just two header bytes. Supply the
         * callback an aligned area large enough for a full 255-byte reply. */
        u64 buffer[33] = { 0 };
        size_t size = r->in_out_buffer.length;
        if (size < 2 || size > sizeof(buffer)) return UACPI_STATUS_INVALID_ARGUMENT;
        memcpy(buffer, r->in_out_buffer.bytes, size);
        uacpi_status ret = connection_access(r->handler_context, r->connection, r->access_length,
                                              function, r->command, 8, buffer, r->region_context);
        memcpy(r->in_out_buffer.bytes, buffer, size);
        return ret;
    }
    default:
        return UACPI_STATUS_UNIMPLEMENTED;
    }
}

static struct acpi_address_space *find_space(uacpi_namespace_node *node, acpi_adr_space_type space)
{
    struct acpi_address_space *s;
    list_for_each_entry(s, &address_spaces, list)
        if (s->node == node && s->space == space) return s;
    return NULL;
}

acpi_status acpi_install_address_space_handler(acpi_handle handle, acpi_adr_space_type space,
                                                acpi_adr_space_handler handler,
                                                acpi_adr_space_setup setup, void *context)
{
    if (!handle || !handler) return AE_BAD_PARAMETER;
    struct acpi_address_space *s = kzalloc(sizeof(*s), GFP_KERNEL);
    if (!s) return AE_NO_MEMORY;
    s->node = acpi_node(handle);
    s->space = space;
    s->handler = handler;
    s->setup = setup;
    s->context = context;
    s->busy = true;
    mutex_init(&s->connection_lock);
    mutex_lock(&address_space_lock);
    if (find_space(s->node, space)) {
        mutex_unlock(&address_space_lock);
        kfree(s);
        return AE_ALREADY_EXISTS;
    }
    list_add_tail(&s->list, &address_spaces);
    mutex_unlock(&address_space_lock);
    /* _REG methods may run here and re-enter other address spaces. */
    uacpi_status rc = uacpi_install_address_space_handler(s->node, space, acpi_region_access, s);
    mutex_lock(&address_space_lock);
    s->busy = false;
    if (rc) list_del(&s->list);
    mutex_unlock(&address_space_lock);
    if (rc) kfree(s);
    return acpi_result(rc);
}
EXPORT_SYMBOL(acpi_install_address_space_handler);

acpi_status acpi_remove_address_space_handler(acpi_handle handle, acpi_adr_space_type space,
                                               acpi_adr_space_handler handler)
{
    if (!handle || !handler) return AE_BAD_PARAMETER;
    mutex_lock(&address_space_lock);
    struct acpi_address_space *s = find_space(acpi_node(handle), space);
    if (!s || s->handler != handler || s->busy) {
        mutex_unlock(&address_space_lock);
        return AE_NOT_EXIST;
    }
    s->busy = true;
    mutex_unlock(&address_space_lock);
    uacpi_status rc = uacpi_uninstall_address_space_handler(s->node, space, acpi_region_access);
    mutex_lock(&address_space_lock);
    if (!rc) list_del(&s->list);
    else s->busy = false;
    mutex_unlock(&address_space_lock);
    if (!rc) kfree(s);
    return acpi_result(rc);
}
EXPORT_SYMBOL(acpi_remove_address_space_handler);

acpi_status acpi_os_read_port(acpi_io_address address, u32 *value, u32 width)
{
    if (!value || address > UINT16_MAX || width / 8 > 0x10000 - address) return AE_BAD_PARAMETER;
    switch (width) {
    case 8: *value = inb(address); break;
    case 16: *value = inw(address); break;
    case 32: *value = inl(address); break;
    default: return AE_BAD_PARAMETER;
    }
    return AE_OK;
}
EXPORT_SYMBOL(acpi_os_read_port);

acpi_status acpi_os_write_port(acpi_io_address address, u32 value, u32 width)
{
    if (address > UINT16_MAX || width / 8 > 0x10000 - address) return AE_BAD_PARAMETER;
    switch (width) {
    case 8: outb(value, address); break;
    case 16: outw(value, address); break;
    case 32: outl(value, address); break;
    default: return AE_BAD_PARAMETER;
    }
    return AE_OK;
}
EXPORT_SYMBOL(acpi_os_write_port);

acpi_status acpi_read_port(acpi_io_address address, u32 *value, u32 width)
{
    return acpi_os_read_port(address, value, width);
}
EXPORT_SYMBOL(acpi_read_port);

acpi_status acpi_write_port(acpi_io_address address, u32 value, u32 width)
{
    return acpi_os_write_port(address, value, width);
}
EXPORT_SYMBOL(acpi_write_port);
