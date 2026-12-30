/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/interrupt.h>
#include <linux/slab.h>
#include <linux/property.h>
#include <linux/sprintf.h>
#include "gpiolib.h"

struct acpi_gpio_info {
    struct acpi_device *adev;
    unsigned int index, pin_index;
    bool irq_only, gpioint, active_low, wake_capable;
    u8 triggering, polarity, io_restriction, pin_config;
    u16 debounce;
    struct gpio_desc *desc;
};

static acpi_status acpi_find_gpio_resource(struct acpi_resource *res, void *context)
{
    struct acpi_gpio_info *info = context;
    if (res->type != ACPI_RESOURCE_TYPE_GPIO) return AE_OK;
    struct acpi_resource_gpio *gpio = &res->data.gpio;
    bool irq = gpio->connection_type == ACPI_RESOURCE_GPIO_TYPE_INT;
    if (info->irq_only && !irq) return AE_OK;
    if (info->index) {
        --info->index;
        return AE_OK;
    }
    info->gpioint = irq;
    info->pin_config = gpio->pin_config;
    info->io_restriction = gpio->io_restriction;
    info->triggering = gpio->triggering;
    info->polarity = gpio->polarity;
    info->wake_capable = gpio->wake_capable;
    info->debounce = gpio->debounce_timeout;
    if (irq) info->active_low = gpio->polarity == ACPI_ACTIVE_LOW;
    acpi_handle handle;
    if (info->pin_index >= gpio->pin_table_length || !gpio->pin_table ||
        !gpio->resource_source.string_ptr ||
        ACPI_FAILURE(acpi_get_handle(info->adev->handle, gpio->resource_source.string_ptr, &handle))) {
        info->desc = ERR_PTR(-EINVAL);
        return AE_CTRL_TERMINATE;
    }
    struct acpi_device *controller = acpi_fetch_acpi_dev(handle);
    struct gpio_device *gdev = controller ?
        gpio_device_find_by_fwnode(acpi_fwnode_handle(controller)) : NULL;
    if (!gdev) {
        info->desc = ERR_PTR(-EPROBE_DEFER);
        return AE_CTRL_TERMINATE;
    }
    info->desc = gpio_device_get_desc(gdev, gpio->pin_table[info->pin_index]);
    if (IS_ERR(info->desc)) gpio_device_put(gdev);
    return AE_CTRL_TERMINATE;
}

/* A _DSD GPIO reference supplies a device, a _CRS resource index, an index
 * within its pin table and a polarity. Without a property, GpioInt indexing
 * is independent of the number of GpioIo resources preceding it. */
static struct gpio_desc *acpi_lookup_gpio(struct acpi_device *adev, const char *con_id,
                                          unsigned int index, bool irq, struct acpi_gpio_info *info)
{
    if (!adev) return ERR_PTR(-ENODEV);
    struct fwnode_handle *node = acpi_fwnode_handle(adev);
    struct fwnode_reference_args args = { 0 };
    char name[128];
    int ret = gpio_prop_name(node, con_id, name, sizeof(name));
    bool named = !ret;
    if (ret && ret != -ENOENT) return ERR_PTR(ret);
    if (named) {
        ret = fwnode_property_get_reference_args(node, name, NULL, 3, index, &args);
        if (ret) return ERR_PTR(ret);
        adev = to_acpi_device_node(args.fwnode);
        if (!adev || args.args[0] > UINT32_MAX || args.args[1] > UINT16_MAX) {
            fwnode_handle_put(args.fwnode);
            return ERR_PTR(-EINVAL);
        }
    }
    if (!named && (con_id || (!irq && !list_empty(&adev->data.properties))))
        return ERR_PTR(-ENOENT);
    *info = (struct acpi_gpio_info) {
        .adev = adev, .index = named ? args.args[0] : index,
        .pin_index = args.args[1], .active_low = args.args[2],
        .irq_only = !named && irq, .desc = ERR_PTR(-ENOENT),
    };
    acpi_status status = acpi_walk_resources(adev->handle, METHOD_NAME__CRS,
                                             acpi_find_gpio_resource, info);
    fwnode_handle_put(args.fwnode);
    if (ACPI_FAILURE(status) && status != AE_NOT_FOUND)
        return ERR_PTR(status == AE_NO_MEMORY ? -ENOMEM : -EIO);
    return info->desc;
}

struct gpio_desc *acpi_find_gpio(struct acpi_device *adev, const char *con_id, unsigned int index,
                                 enum gpiod_flags *flags, unsigned long *lookup)
{
    struct acpi_gpio_info info;
    struct gpio_desc *desc = acpi_lookup_gpio(adev, con_id, index, false, &info);
    if (IS_ERR(desc)) return desc;
    if (info.gpioint || info.io_restriction == ACPI_IO_RESTRICT_INPUT) {
        if (*flags & GPIOD_FLAGS_BIT_DIR_OUT) goto invalid;
        *flags |= GPIOD_IN;
    } else if (info.io_restriction == ACPI_IO_RESTRICT_OUTPUT &&
               (*flags & GPIOD_FLAGS_BIT_DIR_SET) && !(*flags & GPIOD_FLAGS_BIT_DIR_OUT)) {
        goto invalid;
    }
    *lookup = info.active_low ? GPIO_ACTIVE_LOW : GPIO_ACTIVE_HIGH;
    if (info.pin_config == ACPI_PIN_CONFIG_PULLUP) *lookup |= GPIO_PULL_UP;
    if (info.pin_config == ACPI_PIN_CONFIG_PULLDOWN) *lookup |= GPIO_PULL_DOWN;
    if (info.pin_config == ACPI_PIN_CONFIG_NOPULL) *lookup |= GPIO_PULL_DISABLE;
    return desc;
invalid:
    gpio_device_put(desc->gdev);
    return ERR_PTR(-EINVAL);
}

/** @brief Convert an ACPI GpioInt to a Linux IRQ, deferring until the controller binds. */
int acpi_dev_gpio_irq_wake_get_by(struct acpi_device *adev, const char *con_id, int index, bool *wake)
{
    if (index < 0) return -EINVAL;
    struct acpi_gpio_info info;
    struct gpio_desc *desc = acpi_lookup_gpio(adev, con_id, index, true, &info);
    if (IS_ERR(desc)) return PTR_ERR(desc);
    int irq = info.gpioint ? gpiod_to_irq(desc) : -ENOENT;
    if (irq > 0 && info.debounce) {
        int ret = gpiod_set_debounce(desc, (unsigned int)info.debounce * 10);
        if (ret && ret != -ENOTSUPP) irq = ret;
    }
    if (irq > 0 && can_request_irq(irq, 0)) {
        unsigned int type = acpi_dev_get_irq_type(info.triggering, info.polarity);
        if (type && type != irq_get_trigger_type(irq)) {
            int ret = irq_set_irq_type(irq, type);
            if (ret) irq = ret;
        }
    }
    if (irq > 0 && wake) *wake = info.wake_capable;
    gpio_device_put(desc->gdev);
    return irq;
}
EXPORT_SYMBOL_GPL(acpi_dev_gpio_irq_wake_get_by);

static acpi_status acpi_count_gpio_pins(struct acpi_resource *res, void *data)
{
    int *count = data;
    if (res->type == ACPI_RESOURCE_TYPE_GPIO)
        *count += res->data.gpio.pin_table_length;
    return AE_OK;
}

int acpi_gpio_count(const struct fwnode_handle *node, const char *id)
{
    struct acpi_device *adev = to_acpi_device_node(node);
    if (!adev) return -ENOENT;
    int count = gpio_count_references(node, id, 3);
    if (count != -ENOENT || id || !list_empty(&adev->data.properties)) return count;
    count = 0;
    acpi_status status = acpi_walk_resources(adev->handle, METHOD_NAME__CRS,
                                             acpi_count_gpio_pins, &count);
    if (ACPI_FAILURE(status)) return status == AE_NOT_FOUND ? -ENOENT : -EIO;
    return count ? count : -ENOENT;
}

struct acpi_gpio_connection {
    struct list_head node;
    struct gpio_desc *desc;
    unsigned int pin;
};

struct acpi_gpio_event {
    struct list_head node;
    acpi_handle handle;
    unsigned int pin, irq;
    struct gpio_desc *desc;
    bool use_evt;
};

struct acpi_gpio_chip {
    struct acpi_connection_info conn_info;
    struct list_head conns;
    struct mutex conn_lock;
    struct gpio_chip *chip;
    struct list_head events;
    bool has_regions;
};

static void acpi_gpio_chip_dh(acpi_handle handle, void *data)
{
    (void)handle;
    (void)data;
}

static struct gpio_desc *acpi_request_own_gpiod(struct gpio_chip *gc, struct acpi_resource_gpio *gpio,
                                                 unsigned int index, const char *label)
{
    enum gpiod_flags flags = GPIOD_ASIS;
    if (gpio->connection_type == ACPI_RESOURCE_GPIO_TYPE_INT ||
        gpio->io_restriction == ACPI_IO_RESTRICT_INPUT)
        flags = GPIOD_IN;
    else if (gpio->io_restriction == ACPI_IO_RESTRICT_OUTPUT) {
        if (gpio->pin_config == ACPI_PIN_CONFIG_PULLUP) flags = GPIOD_OUT_HIGH;
        if (gpio->pin_config == ACPI_PIN_CONFIG_PULLDOWN) flags = GPIOD_OUT_LOW;
    }
    struct gpio_desc *desc = gpiochip_request_own_desc(gc, gpio->pin_table[index], label,
                                                       GPIO_ACTIVE_HIGH, flags);
    if (IS_ERR(desc) || !gpio->debounce_timeout) return desc;
    int ret = gpiod_set_debounce(desc, gpio->debounce_timeout * 10U);
    if (ret && ret != -ENOTSUPP) {
        gpiochip_free_own_desc(desc);
        return ERR_PTR(ret);
    }
    return desc;
}

static irqreturn_t acpi_gpio_irq_handler(int irq, void *data)
{
    (void)irq;
    struct acpi_gpio_event *event = data;
    if (event->use_evt)
        acpi_execute_simple_method(event->handle, NULL, event->pin);
    else
        acpi_evaluate_object(event->handle, NULL, NULL, NULL);
    return IRQ_HANDLED;
}

static acpi_status acpi_gpiochip_alloc_event(struct acpi_resource *res, void *data)
{
    struct acpi_gpio_chip *achip = data;
    struct gpio_chip *gc = achip->chip;
    struct acpi_resource_gpio *gpio = &res->data.gpio;
    if (res->type != ACPI_RESOURCE_TYPE_GPIO || !gpio->pin_table_length ||
        gpio->connection_type != ACPI_RESOURCE_GPIO_TYPE_INT) return AE_OK;
    unsigned int pin = gpio->pin_table[0];
    acpi_handle handle = ACPI_HANDLE(gc->parent);
    acpi_handle method = NULL;
    bool use_evt = false;
    if (pin <= UINT8_MAX) {
        char name[8];
        snprintf(name, sizeof(name), "_%c%02X", gpio->triggering == ACPI_EDGE_SENSITIVE ? 'E' : 'L', pin);
        if (ACPI_FAILURE(acpi_get_handle(handle, name, &method))) method = NULL;
    }
    if (!method) {
        if (ACPI_FAILURE(acpi_get_handle(handle, "_EVT", &method))) return AE_OK;
        use_evt = true;
    }
    struct gpio_desc *desc = acpi_request_own_gpiod(gc, gpio, 0, "ACPI:Event");
    if (IS_ERR(desc)) return AE_OK;
    int irq = gpiod_to_irq(desc);
    if (irq <= 0) goto put;
    struct acpi_gpio_event *event = kzalloc(sizeof(*event), GFP_KERNEL);
    if (!event) goto put;
    event->desc = desc;
    event->pin = pin;
    event->irq = irq;
    event->handle = method;
    event->use_evt = use_evt;
    unsigned long flags = acpi_dev_get_irq_type(gpio->triggering, gpio->polarity) | IRQF_ONESHOT;
    if (request_threaded_irq(irq, NULL, acpi_gpio_irq_handler, flags, "ACPI:Event", event)) {
        kfree(event);
        goto put;
    }
    list_add_tail(&event->node, &achip->events);
    return AE_OK;
put:
    gpiochip_free_own_desc(desc);
    return AE_OK;
}

static struct gpio_desc *acpi_gpio_region_desc(struct acpi_gpio_chip *achip,
                                                 struct acpi_resource_gpio *gpio,
                                                 unsigned int index, bool read)
{
    unsigned int pin = gpio->pin_table[index];
    struct acpi_gpio_connection *conn;
    list_for_each_entry(conn, &achip->conns, node)
        if (conn->pin == pin) return conn->desc;
    if (gpio->shareable == ACPI_SHARED && read) {
        struct acpi_gpio_event *event;
        list_for_each_entry(event, &achip->events, node)
            if (event->pin == pin) return event->desc;
    }
    conn = kzalloc(sizeof(*conn), GFP_KERNEL);
    if (!conn) return ERR_PTR(-ENOMEM);
    struct gpio_desc *desc = acpi_request_own_gpiod(achip->chip, gpio, index, "ACPI:OpRegion");
    if (IS_ERR(desc)) {
        kfree(conn);
        return desc;
    }
    conn->desc = desc;
    conn->pin = pin;
    list_add_tail(&conn->node, &achip->conns);
    return desc;
}

static acpi_status acpi_gpio_adr_space_handler(u32 function, acpi_physical_address address,
                                               u32 bits, u64 *value, void *context, void *region)
{
    (void)context;
    struct acpi_gpio_chip *achip = region;
    struct acpi_connection_info *info = &achip->conn_info;
    struct acpi_resource *res;
    acpi_status status = acpi_buffer_to_resource(info->connection, info->length, &res);
    if (ACPI_FAILURE(status)) return status;
    struct acpi_resource_gpio *gpio = &res->data.gpio;
    bool read = (function & ACPI_IO_MASK) == ACPI_READ;
    if (res->type != ACPI_RESOURCE_TYPE_GPIO || !value || address >= gpio->pin_table_length ||
        (!read && gpio->io_restriction == ACPI_IO_RESTRICT_INPUT) ||
        address >= 64 || bits > 64 - address) {
        ACPI_FREE(res);
        return AE_BAD_PARAMETER;
    }
    mutex_lock(&achip->conn_lock);
    for (unsigned int i = address; i < address + bits && i < gpio->pin_table_length; ++i) {
        struct gpio_desc *desc = acpi_gpio_region_desc(achip, gpio, i, read);
        if (IS_ERR(desc)) {
            status = PTR_ERR(desc) == -ENOMEM ? AE_NO_MEMORY : AE_ERROR;
            break;
        }
        if (read) {
            int bit = gpiod_get_raw_value_cansleep(desc);
            if (bit < 0) { status = AE_ERROR; break; }
            if (bit) *value |= BIT_ULL(i);
            else *value &= ~BIT_ULL(i);
        } else {
            gpiod_set_raw_value_cansleep(desc, !!(*value & BIT_ULL(i)));
        }
    }
    mutex_unlock(&achip->conn_lock);
    ACPI_FREE(res);
    return status;
}

void acpi_gpiochip_add(struct gpio_chip *gc)
{
    acpi_handle handle = gc->parent ? ACPI_HANDLE(gc->parent) : NULL;
    if (!handle) return;
    struct acpi_gpio_chip *achip = kzalloc(sizeof(*achip), GFP_KERNEL);
    if (!achip) return;
    achip->chip = gc;
    INIT_LIST_HEAD(&achip->conns);
    INIT_LIST_HEAD(&achip->events);
    mutex_init(&achip->conn_lock);
    if (ACPI_FAILURE(acpi_attach_data(handle, acpi_gpio_chip_dh, achip))) {
        kfree(achip);
        return;
    }
    if (gc->to_irq) acpi_walk_resources(handle, METHOD_NAME__AEI, acpi_gpiochip_alloc_event, achip);
    achip->has_regions = ACPI_SUCCESS(acpi_install_address_space_handler(handle, ACPI_ADR_SPACE_GPIO,
                                                        acpi_gpio_adr_space_handler, NULL, achip));
}

void acpi_gpiochip_remove(struct gpio_chip *gc)
{
    acpi_handle handle = gc->parent ? ACPI_HANDLE(gc->parent) : NULL;
    struct acpi_gpio_chip *achip;
    if (!handle || ACPI_FAILURE(acpi_get_data(handle, acpi_gpio_chip_dh, (void **)&achip)) ||
        achip->chip != gc) return;
    if (achip->has_regions)
        acpi_remove_address_space_handler(handle, ACPI_ADR_SPACE_GPIO, acpi_gpio_adr_space_handler);
    acpi_detach_data(handle, acpi_gpio_chip_dh);
    struct acpi_gpio_event *event, *next;
    list_for_each_entry_safe(event, next, &achip->events, node) {
        free_irq(event->irq, event);
        gpiochip_free_own_desc(event->desc);
        list_del(&event->node);
        kfree(event);
    }
    struct acpi_gpio_connection *conn, *tmp;
    list_for_each_entry_safe(conn, tmp, &achip->conns, node) {
        gpiochip_free_own_desc(conn->desc);
        list_del(&conn->node);
        kfree(conn);
    }
    kfree(achip);
}
