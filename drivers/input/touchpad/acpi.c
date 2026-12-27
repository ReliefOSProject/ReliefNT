/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <reliefnt/apic.h>
#include <reliefnt/console.h>
#include <reliefnt/devfs.h>
#include <reliefnt/i2c_touchpad.h>
#include <reliefnt/kthread.h>
#include <reliefnt/lock.h>
#include <reliefnt/pci.h>
#include <reliefnt/storage.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/time.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include "internal.h"

#define INTEL_VENDOR 0x8086u
#define CANNON_LAKE_LPSS_I2C1 0xa369u
#define RESET_TIMEOUT_TICKS RELIEFNT_TICK_HZ
#define POWER_SETTLE_TICKS (6u * RELIEFNT_TICK_HZ / 100u)

struct touchpad_resources {
    uacpi_namespace_node *controller, *gpio;
    uint64_t communities[4];
    uint32_t gsi, speed;
    uint16_t address, pin;
    bool irq_found, active_low;
};

enum touchpad_irq_state { NO_IRQ, DEVICE_IRQ, OTHER_IRQ };

static struct i2c_touchpad {
    struct pci_device pci;
    struct pci_root_bar bar;
    struct dw_i2c bus;
    struct cnl_gpio_irq gpio;
    struct hid_i2c hid;
    struct kthread *worker, *waiter;
    char acpi_id[16];
    enum touchpad_irq_state pending;
    bool irq_claimed, powered, published;
} touchpad;

static uacpi_namespace_node *resource_node(uacpi_namespace_node *scope,
                                            const uacpi_resource_source *source)
{
    uacpi_namespace_node *node;
    if (!source->length || !source->string || !source->string[0] ||
        uacpi_namespace_node_resolve_from_aml_namepath(scope, source->string, &node))
        return NULL;
    return node;
}

static bool parse_irq(const uacpi_resource *entry, uint32_t *gsi, bool *active_low,
                       bool require_exclusive)
{
    if (entry->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        const uacpi_resource_extended_irq *irq = &entry->extended_irq;
        if (irq->direction != UACPI_CONSUMER || irq->num_irqs != 1 ||
            irq->triggering != UACPI_TRIGGERING_LEVEL || irq->source.length ||
            irq->polarity > UACPI_POLARITY_ACTIVE_LOW ||
            (require_exclusive && irq->sharing != UACPI_EXCLUSIVE))
            return false;
        *gsi = irq->irqs[0];
        *active_low = irq->polarity == UACPI_POLARITY_ACTIVE_LOW;
        return true;
    }
    if (entry->type == UACPI_RESOURCE_TYPE_IRQ) {
        const uacpi_resource_irq *irq = &entry->irq;
        if (irq->num_irqs != 1 || irq->triggering != UACPI_TRIGGERING_LEVEL ||
            irq->polarity > UACPI_POLARITY_ACTIVE_LOW ||
            (require_exclusive && irq->sharing != UACPI_EXCLUSIVE))
            return false;
        *gsi = irq->irqs[0];
        *active_low = irq->polarity == UACPI_POLARITY_ACTIVE_LOW;
        return true;
    }
    return false;
}

static bool read_touchpad_resources(uacpi_namespace_node *node, struct touchpad_resources *config)
{
    uacpi_resources *resources;
    if (uacpi_get_current_resources(node, &resources)) return false;
    bool valid = true;
    for (const uacpi_resource *entry = resources->entries; valid &&
         entry->type != UACPI_RESOURCE_TYPE_END_TAG; entry = UACPI_NEXT_RESOURCE(entry)) {
        switch (entry->type) {
        case UACPI_RESOURCE_TYPE_SERIAL_I2C_CONNECTION: {
            const uacpi_resource_i2c_connection *i2c = &entry->i2c_connection;
            valid = !config->controller && i2c->addressing_mode == UACPI_I2C_7BIT &&
                i2c->common.mode == UACPI_MODE_CONTROLLER_INITIATED &&
                i2c->common.direction == UACPI_CONSUMER && i2c->common.sharing == UACPI_EXCLUSIVE &&
                i2c->common.source.index == 0;
            config->controller = resource_node(node, &i2c->common.source);
            config->address = i2c->slave_address;
            config->speed = i2c->connection_speed;
            break;
        }
        case UACPI_RESOURCE_TYPE_GPIO_CONNECTION: {
            const uacpi_resource_gpio_connection *gpio = &entry->gpio_connection;
            if (gpio->type != UACPI_GPIO_CONNECTION_INTERRUPT) break;
            valid = !config->irq_found && gpio->direction == UACPI_CONSUMER &&
                gpio->pin_table_length == 1 && gpio->intr.triggering == UACPI_TRIGGERING_LEVEL &&
                gpio->intr.polarity <= UACPI_POLARITY_ACTIVE_LOW &&
                gpio->intr.sharing == UACPI_EXCLUSIVE && gpio->source.index == 0;
            config->gpio = resource_node(node, &gpio->source);
            valid = valid && config->gpio;
            if (valid) config->pin = gpio->pin_table[0];
            config->active_low = gpio->intr.polarity == UACPI_POLARITY_ACTIVE_LOW;
            config->irq_found = valid;
            break;
        }
        case UACPI_RESOURCE_TYPE_IRQ:
        case UACPI_RESOURCE_TYPE_EXTENDED_IRQ:
            valid = !config->irq_found && parse_irq(entry, &config->gsi, &config->active_low, true);
            config->irq_found = valid;
            break;
        }
    }
    uacpi_free_resources(resources);
    return valid && config->controller && config->irq_found;
}

static bool read_gpio_resources(struct touchpad_resources *config, bool *parent_low)
{
    static const char *const ids[] = {"INT3450", NULL};
    if (!uacpi_device_matches_pnp_id(config->gpio, ids)) return false;
    uacpi_resources *resources;
    if (uacpi_get_current_resources(config->gpio, &resources)) return false;
    unsigned count = 0;
    bool valid = true, has_irq = false;
    for (const uacpi_resource *entry = resources->entries; valid &&
         entry->type != UACPI_RESOURCE_TYPE_END_TAG; entry = UACPI_NEXT_RESOURCE(entry)) {
        if (entry->type == UACPI_RESOURCE_TYPE_FIXED_MEMORY32) {
            const uacpi_resource_fixed_memory32 *memory = &entry->fixed_memory32;
            valid = count < 4 && memory->length >= 0x10000 && memory->address &&
                    memory->write_status == UACPI_WRITABLE;
            if (valid) config->communities[count++] = memory->address;
        } else if (entry->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ ||
                   entry->type == UACPI_RESOURCE_TYPE_IRQ) {
            valid = !has_irq && parse_irq(entry, &config->gsi, parent_low, false);
            has_irq = valid;
        }
    }
    uacpi_free_resources(resources);
    return valid && count == 4 && has_irq;
}

static bool descriptor_register(uacpi_namespace_node *node, uint16_t *reg)
{
    /* HID-over-I2C descriptor register method, revision 1, function 1. */
    static const uint8_t guid[] = {0xf7, 0xf6, 0xdf, 0x3c, 0x67, 0x42, 0x55, 0x45,
        0xad, 0x05, 0xb3, 0x0a, 0x3d, 0x89, 0x38, 0xde};
    uacpi_object *arguments[] = {
        uacpi_object_create_buffer((uacpi_data_view){.const_bytes = guid, .length = sizeof(guid)}),
        uacpi_object_create_integer(1), uacpi_object_create_integer(1),
        uacpi_object_create_package((uacpi_object_array){0}),
    };
    uint64_t value = 0;
    const uacpi_object_array args = {.objects = arguments, .count = 4};
    bool valid = false;
    if (arguments[0] && arguments[1] && arguments[2] && arguments[3])
        valid = uacpi_eval_integer(node, "_DSM", &args, &value) == UACPI_STATUS_OK &&
                value <= UINT16_MAX;
    for (unsigned i = 0; i < 4; ++i)
        if (arguments[i]) uacpi_object_unref(arguments[i]);
    if (valid) *reg = value;
    return valid;
}

static bool root_controller(uacpi_namespace_node *node, struct pci_device *pci,
                            uacpi_namespace_node **root)
{
    static const char *const ids[] = {"PNP0A08", "PNP0A03", NULL};
    uint64_t address, bus = 0, segment = 0;
    *root = uacpi_namespace_node_parent(node);
    if (!*root || !uacpi_device_matches_pnp_id(*root, ids) ||
        uacpi_eval_simple_integer(node, "_ADR", &address) ||
        (address >> 16) > 31 || (address & 0xffffu) > 7)
        return false;
    uacpi_status status = uacpi_eval_simple_integer(*root, "_BBN", &bus);
    if ((status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND) || bus > UINT8_MAX)
        return false;
    status = uacpi_eval_simple_integer(*root, "_SEG", &segment);
    if ((status != UACPI_STATUS_OK && status != UACPI_STATUS_NOT_FOUND) || segment != 0)
        return false;
    return pci_read_device(bus, address >> 16, address & 0xffffu, pci) == 0 &&
           pci->vendor_id == INTEL_VENDOR && pci->device_id == CANNON_LAKE_LPSS_I2C1 &&
           pci->class_code == 0x0c && pci->subclass == 0x80;
}

static bool memory_window(const uacpi_resource *entry, uint64_t *start, uint64_t *end)
{
    const uacpi_resource_address_common *common;
    uint64_t min, max, length, translation;
    if (entry->type == UACPI_RESOURCE_TYPE_ADDRESS32) {
        const uacpi_resource_address32 *address = &entry->address32;
        common = &address->common;
        min = address->minimum; max = address->maximum;
        length = address->address_length; translation = address->translation_offset;
    } else if (entry->type == UACPI_RESOURCE_TYPE_ADDRESS64) {
        const uacpi_resource_address64 *address = &entry->address64;
        common = &address->common;
        min = address->minimum; max = address->maximum;
        length = address->address_length; translation = address->translation_offset;
    } else {
        return false;
    }
    if (common->type != UACPI_RANGE_MEMORY || common->direction != UACPI_PRODUCER ||
        common->decode_type != UACPI_POSITIVE_DECODE || translation ||
        common->attribute.memory.range_type != UACPI_RANGE_TYPE_MEMORY ||
        common->attribute.memory.translation || common->attribute.memory.write_status != UACPI_WRITABLE ||
        !length || min > max || length - 1 > max - min || length > UINT64_MAX - min)
        return false;
    *start = min;
    *end = min + length;
    return true;
}

static bool claim_bar(uacpi_namespace_node *root)
{
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    bool claimed = pci_claim_root_bar0(&touchpad.pci, 0, 0, &touchpad.bar);
    kernel_execution_unlock_irqrestore(flags);
    if (claimed) return true;

    uacpi_resources *resources;
    if (uacpi_get_current_resources(root, &resources)) return false;
    for (const uacpi_resource *entry = resources->entries; !claimed &&
         entry->type != UACPI_RESOURCE_TYPE_END_TAG; entry = UACPI_NEXT_RESOURCE(entry)) {
        uint64_t first, end;
        if (!memory_window(entry, &first, &end)) continue;
        kernel_execution_lock_irqsave(&flags);
        claimed = pci_claim_root_bar0(&touchpad.pci, first, end, &touchpad.bar);
        kernel_execution_unlock_irqrestore(flags);
    }
    uacpi_free_resources(resources);
    return claimed;
}

static bool set_d0(uacpi_namespace_node *node)
{
    uacpi_status status = uacpi_execute_simple(node, "_PS0");
    return status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
}

static void touchpad_interrupt(void *context)
{
    struct i2c_touchpad *device = context;
    enum touchpad_irq_state state = DEVICE_IRQ;
    if (device->gpio.regs) {
        if (cnl_gpio_pending(&device->gpio))
            cnl_gpio_enable(&device->gpio, false);
        else
            state = OTHER_IRQ;
    }
    __atomic_store_n(&device->pending, state, __ATOMIC_RELEASE);
    kthread_wake(device->waiter);
}

static void arm_touchpad_irq(struct i2c_touchpad *device)
{
    if (device->gpio.regs) cnl_gpio_enable(&device->gpio, true);
    irq_platform_enable(true);
}

static enum touchpad_irq_state consume_irq(struct i2c_touchpad *device)
{
    return __atomic_exchange_n(&device->pending, NO_IRQ, __ATOMIC_ACQUIRE);
}

static int wait_ticks(uint64_t ticks)
{
    uint64_t end = time_ticks() + ticks;
    while (time_ticks() < end) {
        int rc = kthread_sleep_until(end);
        if (rc) return rc;
        if (kthread_should_stop()) return -EINTR;
    }
    return 0;
}

static int reset_device(struct i2c_touchpad *device)
{
    int rc = hid_i2c_power(&device->hid, true);
    if (rc) return rc;
    device->powered = true;
    if ((rc = wait_ticks(POWER_SETTLE_TICKS)) ||
        (rc = hid_i2c_reset(&device->hid)))
        return rc;
    arm_touchpad_irq(device);
    uint64_t end = time_ticks() + RESET_TIMEOUT_TICKS;
    while (time_ticks() < end) {
        enum touchpad_irq_state irq = consume_irq(device);
        if (irq == OTHER_IRQ) { rc = -EBUSY; goto stop; }
        if (irq == DEVICE_IRQ) {
            rc = hid_i2c_read_input(&device->hid);
            if (rc <= 0) goto stop; /* Zero is the reset acknowledgement. */
            arm_touchpad_irq(device); /* An older report was queued before RESET. */
        }
        rc = kthread_sleep_until(end);
        if (rc) goto stop;
        if (kthread_should_stop()) { rc = -EINTR; goto stop; }
    }
    rc = -ETIMEDOUT;
stop:
    irq_platform_enable(false);
    if (device->gpio.regs) cnl_gpio_enable(&device->gpio, false);
    (void)consume_irq(device);
    if (!rc) {
        /* Reassert the protocol power state after reset, as in Linux. */
        rc = hid_i2c_power(&device->hid, true);
        if (!rc) rc = wait_ticks(POWER_SETTLE_TICKS);
    }
    return rc;
}

static void release_contacts(struct hid_i2c *hid)
{
    hid->frame = (struct hid_touch_frame){0};
    input_touchpad_report(NULL, 0, 0);
}

static bool announce_touchpad(void)
{
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    int rc = devtmpfs_refresh();
    if (!rc) sysfs_input_add_event(STORAGE_DEV_KIND_TOUCHPAD);
    kernel_execution_unlock_irqrestore(flags);
    return rc == 0;
}

static int touchpad_worker(void *context)
{
    struct i2c_touchpad *device = context;
    struct hid_i2c *hid = &device->hid;
    /* Publish the uevent after devtmpfs can service an immediate open. */
    while (!kthread_should_stop() && !announce_touchpad())
        if (wait_ticks(RELIEFNT_TICK_HZ)) return 0;
    if (kthread_should_stop()) return 0;

    unsigned errors = 0;
    bool configure_mode = false;
    arm_touchpad_irq(device);
    while (!kthread_should_stop()) {
        enum touchpad_irq_state irq = consume_irq(device);
        int rc = 0;
        if (configure_mode) {
            rc = hid_i2c_set_touchpad_mode(hid);
            configure_mode = rc != 0;
            if (!rc) arm_touchpad_irq(device);
        } else if (irq == DEVICE_IRQ) {
            int bytes = hid_i2c_read_input(hid);
            if (!bytes) {
                release_contacts(hid);
                rc = hid_i2c_set_touchpad_mode(hid);
                configure_mode = rc != 0;
            } else if (bytes < 0) {
                rc = bytes;
            } else {
                enum hid_touch_result result = hid_touch_decode(&hid->layout, &hid->frame,
                    hid->packet + 2, (size_t)bytes, time_uptime_ms());
                if (result == HID_TOUCH_FRAME)
                    input_touchpad_report(hid->frame.contacts, hid->frame.count,
                                           hid->frame.current_buttons);
                else if (result == HID_TOUCH_INVALID)
                    rc = -EPROTO;
            }
            if (!rc) arm_touchpad_irq(device);
        } else if (irq == OTHER_IRQ) {
            rc = -EBUSY;
        }

        if (rc) {
            release_contacts(hid);
            if (errors == 0)
                console_warn("[i2c-hid] %s input error (%d)\n", device->acpi_id, rc);
            if (errors < 4) ++errors;
            if (wait_ticks((1u << errors) * RELIEFNT_TICK_HZ / 20u))
                break;
            if (!configure_mode) arm_touchpad_irq(device);
            else continue;
        } else if (irq == DEVICE_IRQ) {
            errors = 0;
        }

        uint64_t deadline = UINT64_MAX;
        if (hid->frame.expected) {
            uint64_t now = time_uptime_ms();
            if (now >= hid->frame.expires)
                release_contacts(hid);
            else
                deadline = time_ticks() + ((hid->frame.expires - now) * RELIEFNT_TICK_HZ + 999u) / 1000u;
        }
        if (kthread_sleep_until(deadline)) break;
    }
    irq_platform_enable(false);
    if (device->gpio.regs) cnl_gpio_enable(&device->gpio, false);
    release_contacts(hid);
    return 0;
}

static int drop_touchpad(struct i2c_touchpad *device)
{
    int rc;
    if (device->worker) {
        rc = kthread_stop(device->worker, NULL);
        if (rc) return rc;
    }
    /* An already queued IRQ must not wake a freed worker. */
    if (device->irq_claimed) {
        irq_platform_remove();
        device->irq_claimed = false;
    }
    if (device->worker) {
        rc = kthread_destroy(device->worker);
        if (rc) return rc;
        device->worker = NULL;
    }
    cnl_gpio_stop(&device->gpio);
    if (device->powered) (void)hid_i2c_power(&device->hid, false);
    dw_i2c_stop(&device->bus);
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    pci_release_root_bar0(&device->pci, &device->bar);
    kernel_execution_unlock_irqrestore(flags);
    device->powered = false;
    device->waiter = NULL;
    return 0;
}

static int touchpad_start(uacpi_namespace_node *node, const char **stage)
{
    struct i2c_touchpad *device = &touchpad;
    struct touchpad_resources config = {0};
    uacpi_namespace_node *root;
    uint16_t reg;
    *stage = "ACPI resources";
    if (!read_touchpad_resources(node, &config))
        return -ENODEV;
    *stage = "LPSS PCI controller";
    if (!root_controller(config.controller, &device->pci, &root))
        return -ENODEV;
    *stage = "GPIO resources";
    bool parent_low = config.active_low;
    if (config.gpio && !read_gpio_resources(&config, &parent_low))
        return -EINVAL;
    *stage = "HID descriptor register";
    if (!descriptor_register(node, &reg)) return -EPROTO;
    *stage = "ACPI D0";
    if (!set_d0(config.controller) || !set_d0(node)) return -EIO;
    *stage = "LPSS PCI BAR0";
    if (!claim_bar(root)) return -ENXIO;
    console_debug("[i2c-hid] %s addr=0x%02x speed=%u pci=%02x:%02x.%u route=%s gsi=%u pin=%u active_low=%u descriptor_reg=0x%04x\n",
                  device->acpi_id, (unsigned)config.address, config.speed,
                  (unsigned)device->pci.bus, (unsigned)device->pci.slot, (unsigned)device->pci.function,
                  config.gpio ? "GPIO" : "IOAPIC", config.gsi, (unsigned)config.pin,
                  (unsigned)config.active_low, (unsigned)reg);
    *stage = "DesignWare I2C setup";
    int rc = dw_i2c_init(&device->bus, device->bar.mmio, device->bar.base,
                         config.address, config.speed);
    if (rc) return rc;
    *stage = "interrupt route";
    device->waiter = kthread_current();
    if (!irq_platform_install(config.gsi, true, parent_low, touchpad_interrupt, device))
        return -EBUSY;
    device->irq_claimed = true;
    if (config.gpio && !cnl_gpio_init(&device->gpio, config.communities, config.pin, config.active_low))
        return -EIO;
    *stage = "HID descriptor";
    rc = hid_i2c_descriptor(&device->hid, &device->bus, reg);
    if (rc && rc != -EPROTO && !wait_ticks(2))
        rc = hid_i2c_descriptor(&device->hid, &device->bus, reg);
    if (rc) return rc;
    *stage = "HID reset";
    rc = reset_device(device);
    if (rc == -ETIMEDOUT && !wait_ticks(2)) rc = reset_device(device);
    if (rc) return rc;
    console_debug("[i2c-hid] %s HID reset acknowledged\n", device->acpi_id);
    *stage = "HID multitouch reports";
    rc = hid_i2c_setup(&device->hid);
    if (rc) return rc;
    *stage = "evdev registration";
    rc = kthread_create(touchpad_worker, device, "i2c-touchpad", NULL, 0, &device->worker);
    if (rc) return rc;
    const struct hid_i2c *hid = &device->hid;
    struct input_touchpad_info info = {
        .id = {BUS_I2C, hid->vendor, hid->product, hid->version},
        .x = hid->layout.x, .y = hid->layout.y, .slots = hid->layout.slots,
        .buttons = hid->layout.buttons, .buttonpad = hid->buttonpad,
        .confidence = hid->layout.confidence,
    };
    struct text_stream name = {.buffer = info.name, .capacity = sizeof(info.name) - 1};
    text_string(&name, device->acpi_id);
    text_string(&name, " Touchpad");
    struct text_stream phys = {.buffer = info.phys, .capacity = sizeof(info.phys) - 1};
    text_string(&phys, "i2c-");
    text_string(&phys, device->acpi_id);
    text_string(&phys, ":00/input0");
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    rc = input_touchpad_register(&info);
    if (!rc) devtmpfs_notify();
    kernel_execution_unlock_irqrestore(flags);
    if (rc) return rc;
    device->published = true;
    device->waiter = device->worker;
    kthread_wake(device->worker);
    console_info("[i2c-hid] %s %04x:%04x on %02x:%02x.%u, %s GSI %u, %u contacts\n",
                 device->acpi_id, (unsigned)hid->vendor, (unsigned)hid->product, (unsigned)device->pci.bus,
                 (unsigned)device->pci.slot, (unsigned)device->pci.function,
                 config.gpio ? "GPIO" : "IOAPIC", (unsigned)config.gsi, (unsigned)info.slots);
    return 0;
}

static uacpi_iteration_decision probe_touchpad(void *context, uacpi_namespace_node *node,
                                               uacpi_u32 depth)
{
    (void)depth;
    *(bool *)context = true;
    /* These firmware IDs also advertise PNP0C50 on devices Linux excludes. */
    static const char *const excluded_ids[] = {"CHPN0001", "IDEA5002", NULL};
    if (uacpi_device_matches_pnp_id(node, excluded_ids))
        return UACPI_ITERATION_DECISION_CONTINUE;

    touchpad = (struct i2c_touchpad){0};
    uacpi_id_string *id = NULL;
    (void)uacpi_eval_hid(node, &id);
    struct text_stream label = {.buffer = touchpad.acpi_id, .capacity = sizeof(touchpad.acpi_id) - 1};
    text_string(&label, id ? id->value : "HID-I2C");
    uacpi_free_id_string(id);
    console_info("[i2c-hid] %s probing\n", touchpad.acpi_id);

    const char *stage;
    int rc = touchpad_start(node, &stage);
    if (!rc) return UACPI_ITERATION_DECISION_BREAK;
    console_warn("[i2c-hid] %s %s failed (%d)\n", touchpad.acpi_id, stage, rc);
    rc = drop_touchpad(&touchpad);
    if (rc) {
        console_error("[i2c-hid] %s cleanup failed (%d)\n", touchpad.acpi_id, rc);
        return UACPI_ITERATION_DECISION_BREAK;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

void i2c_touchpad_probe(void)
{
    if (touchpad.published || touchpad.worker) return;
    /* Match _HID or _CID and honor _STA, as the Linux ACPI I2C-HID driver does. */
    static const char *const ids[] = {"PNP0C50", "ACPI0C50", NULL};
    bool found = false;
    uacpi_status status = uacpi_find_devices_at(uacpi_namespace_root(), ids, probe_touchpad, &found);
    if (status)
        console_warn("[i2c-hid] ACPI discovery failed (%u)\n", (unsigned)status);
    else if (!found)
        console_debug("[i2c-hid] no ACPI HID-over-I2C devices found\n");
}

void i2c_touchpad_stop(void)
{
    if (touchpad.published) {
        int rc = drop_touchpad(&touchpad);
        if (rc) console_error("[i2c-hid] %s cleanup failed (%d)\n", touchpad.acpi_id, rc);
    }
}
