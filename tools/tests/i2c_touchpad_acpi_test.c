/* SPDX-License-Identifier: Apache-2.0 */
/* Exercise the production probe with firmware and hardware boundary fixtures. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/errno.h>
#include <reliefnt/apic.h>
#include <reliefnt/console.h>
#include <reliefnt/devfs.h>
#include <reliefnt/i2c_touchpad.h>
#include <reliefnt/kthread.h>
#include <reliefnt/lock.h>
#include <reliefnt/pci.h>
#include <reliefnt/time.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include "../../drivers/input/touchpad/internal.h"

struct uacpi_namespace_node {
    const char *hid, *cid;
    bool present, gpio, fail_reports, fail_registration;
    uint16_t controller_id;
};

struct uacpi_object { uint64_t value; };
struct kthread { unsigned index; };

static struct uacpi_namespace_node namespace_root, controller, gpio_controller = {.hid = "INT3450"};
static struct uacpi_namespace_node nodes[4], *current_device;
static struct kthread probe_thread, worker_thread;
static struct input_touchpad_info registered;
static unsigned node_count, callbacks, claims, releases, registrations, power_offs;
static unsigned live_claims, live_irqs, stopped_buses, created_workers, stopped_workers;
static uint64_t ticks;
static bool reset_pending, fail_cleanup, fail_enumeration;
static void (*interrupt_handler)(void *);
static void *interrupt_context;
static char logs[4096];

uacpi_namespace_node *uacpi_namespace_root(void) { return &namespace_root; }

uacpi_bool uacpi_device_matches_pnp_id(uacpi_namespace_node *node, const char *const *ids)
{
    for (; *ids; ++ids)
        if ((node->hid && !strcmp(node->hid, *ids)) ||
            (node->cid && !strcmp(node->cid, *ids)))
            return UACPI_TRUE;
    return UACPI_FALSE;
}

uacpi_status uacpi_find_devices_at(uacpi_namespace_node *parent, const char *const *ids,
                                   uacpi_iteration_callback callback, void *context)
{
    assert(parent == &namespace_root);
    if (fail_enumeration) return UACPI_STATUS_INTERNAL_ERROR;
    for (unsigned i = 0; i < node_count; ++i) {
        if (!nodes[i].present || !uacpi_device_matches_pnp_id(&nodes[i], ids)) continue;
        ++callbacks;
        if (callback(context, &nodes[i], 4) == UACPI_ITERATION_DECISION_BREAK) break;
    }
    return UACPI_STATUS_OK;
}

/* Keep the original API available so this fixture also detects the old bug. */
uacpi_status uacpi_find_devices(const char *id, uacpi_iteration_callback callback, void *context)
{
    const char *const ids[] = {id, NULL};
    return uacpi_find_devices_at(&namespace_root, ids, callback, context);
}

uacpi_status uacpi_eval_hid(uacpi_namespace_node *node, uacpi_id_string **out)
{
    assert(node->hid);
    *out = malloc(sizeof(**out));
    assert(*out);
    **out = (uacpi_id_string){.value = (char *)node->hid, .size = strlen(node->hid) + 1};
    return UACPI_STATUS_OK;
}

void uacpi_free_id_string(uacpi_id_string *id) { free(id); }

uacpi_namespace_node *uacpi_namespace_node_parent(uacpi_namespace_node *node)
{
    assert(node == &controller);
    return &namespace_root;
}

uacpi_status uacpi_namespace_node_resolve_from_aml_namepath(
    uacpi_namespace_node *scope, const char *path, uacpi_namespace_node **out)
{
    assert(scope == current_device);
    if (!strcmp(path, "\\_SB.PCI0.I2C1")) *out = &controller;
    else {
        assert(!strcmp(path, "\\_SB.PCI0.GPI0"));
        *out = &gpio_controller;
    }
    return UACPI_STATUS_OK;
}

static void interrupt_resource(uacpi_resource *entry)
{
    entry->type = UACPI_RESOURCE_TYPE_EXTENDED_IRQ;
    entry->extended_irq = (uacpi_resource_extended_irq){
        .direction = UACPI_CONSUMER, .triggering = UACPI_TRIGGERING_LEVEL,
        .polarity = UACPI_POLARITY_ACTIVE_LOW, .sharing = UACPI_EXCLUSIVE,
        .wake_capability = UACPI_WAKE_CAPABLE, .num_irqs = 1,
    };
    entry->extended_irq.irqs[0] = 33;
}

uacpi_status uacpi_get_current_resources(uacpi_namespace_node *node, uacpi_resources **out)
{
    static uacpi_resource entries[6];
    static uacpi_resources resources = {.entries = entries, .length = sizeof(entries)};
    memset(entries, 0, sizeof(entries));
    for (unsigned i = 0; i < 6; ++i) entries[i].length = sizeof(entries[i]);
    if (node == &gpio_controller) {
        for (unsigned i = 0; i < 4; ++i) {
            entries[i].type = UACPI_RESOURCE_TYPE_FIXED_MEMORY32;
            entries[i].fixed_memory32 = (uacpi_resource_fixed_memory32){
                .write_status = UACPI_WRITABLE, .address = 0xfd000000u + i * 0x10000u,
                .length = 0x10000,
            };
        }
        interrupt_resource(&entries[4]);
        entries[5].type = UACPI_RESOURCE_TYPE_END_TAG;
    } else {
        current_device = node;
        entries[0].type = UACPI_RESOURCE_TYPE_SERIAL_I2C_CONNECTION;
        entries[0].i2c_connection = (uacpi_resource_i2c_connection){
            .common = {.mode = UACPI_MODE_CONTROLLER_INITIATED, .direction = UACPI_CONSUMER,
                .sharing = UACPI_EXCLUSIVE, .source = {
                    .string = "\\_SB.PCI0.I2C1", .length = sizeof("\\_SB.PCI0.I2C1")}},
            .addressing_mode = UACPI_I2C_7BIT, .slave_address = 0x2c, .connection_speed = 400000,
        };
        if (node->gpio) {
            static uint16_t pin = 32;
            entries[1].type = UACPI_RESOURCE_TYPE_GPIO_CONNECTION;
            entries[1].gpio_connection = (uacpi_resource_gpio_connection){
                .type = UACPI_GPIO_CONNECTION_INTERRUPT, .direction = UACPI_CONSUMER,
                .intr = {.triggering = UACPI_TRIGGERING_LEVEL, .polarity = UACPI_POLARITY_ACTIVE_LOW,
                    .sharing = UACPI_EXCLUSIVE, .wake_capability = UACPI_WAKE_CAPABLE},
                .source = {.string = "\\_SB.PCI0.GPI0", .length = sizeof("\\_SB.PCI0.GPI0")},
                .pin_table_length = 1, .pin_table = &pin,
            };
        } else {
            interrupt_resource(&entries[1]);
        }
        entries[2].type = UACPI_RESOURCE_TYPE_END_TAG;
    }
    *out = &resources;
    return UACPI_STATUS_OK;
}

void uacpi_free_resources(uacpi_resources *resources) { assert(resources); }

uacpi_status uacpi_eval_simple_integer(uacpi_namespace_node *node, const char *method, uacpi_u64 *out)
{
    if (node == &controller) {
        assert(!strcmp(method, "_ADR"));
        *out = 0x00150001;
        return UACPI_STATUS_OK;
    }
    assert(node == &namespace_root && (!strcmp(method, "_BBN") || !strcmp(method, "_SEG")));
    *out = 0;
    return UACPI_STATUS_NOT_FOUND;
}

static uacpi_object *new_object(uint64_t value)
{
    uacpi_object *object = malloc(sizeof(*object));
    assert(object);
    object->value = value;
    return object;
}

uacpi_object *uacpi_object_create_integer(uacpi_u64 value) { return new_object(value); }
uacpi_object *uacpi_object_create_buffer(uacpi_data_view view)
{
    static const uint8_t guid[] = {0xf7,0xf6,0xdf,0x3c,0x67,0x42,0x55,0x45,
        0xad,0x05,0xb3,0x0a,0x3d,0x89,0x38,0xde};
    assert(view.length == sizeof(guid) && !memcmp(view.const_bytes, guid, sizeof(guid)));
    return new_object(0);
}
uacpi_object *uacpi_object_create_package(uacpi_object_array values)
{ assert(!values.count); return new_object(0); }
void uacpi_object_unref(uacpi_object *object) { free(object); }

uacpi_status uacpi_eval_integer(uacpi_namespace_node *node, const char *method,
                               const uacpi_object_array *args, uacpi_u64 *out)
{
    assert(node == current_device && !strcmp(method, "_DSM"));
    assert(args->count == 4 && args->objects[1]->value == 1 && args->objects[2]->value == 1);
    *out = 0x20;
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_execute_simple(uacpi_namespace_node *node, const char *method)
{
    assert((node == current_device || node == &controller) && !strcmp(method, "_PS0"));
    return UACPI_STATUS_OK;
}

int pci_read_device(uint8_t bus, uint8_t slot, uint8_t function, struct pci_device *out)
{
    assert(!bus && slot == 21 && function == 1);
    *out = (struct pci_device){.bus = bus, .slot = slot, .function = function,
        .vendor_id = 0x8086, .device_id = current_device->controller_id,
        .class_code = 0x0c, .subclass = 0x80};
    return 0;
}

bool pci_claim_root_bar0(const struct pci_device *pci, uint64_t first, uint64_t end,
                         struct pci_root_bar *bar)
{
    assert(pci->device_id == 0xa369 && !first && !end && !live_claims);
    *bar = (struct pci_root_bar){.mmio = &controller, .base = 0xfe000000, .length = 0x1000};
    ++claims;
    ++live_claims;
    return true;
}

void pci_release_root_bar0(const struct pci_device *pci, struct pci_root_bar *bar)
{
    (void)pci;
    if (bar->mmio) {
        assert(live_claims == 1);
        --live_claims;
        ++releases;
    }
    *bar = (struct pci_root_bar){0};
}

void kernel_execution_lock_irqsave(uint64_t *flags) { *flags = 0; }
void kernel_execution_unlock_irqrestore(uint64_t flags) { assert(!flags); }
uint64_t time_ticks(void) { return ticks; }
uint64_t time_uptime_ms(void) { return ticks * 1000 / RELIEFNT_TICK_HZ; }
struct kthread *kthread_current(void) { return &probe_thread; }
bool kthread_should_stop(void) { return false; }
int kthread_sleep_until(uint64_t deadline) { assert(deadline != UINT64_MAX); ticks = deadline; return 0; }
bool kthread_wake(struct kthread *thread) { assert(thread); return true; }

int kthread_create(kthread_fn function, void *context, const char *name, struct module *owner,
                   uint32_t cpu, struct kthread **out)
{
    assert(function && context && !strcmp(name, "i2c-touchpad") && !owner && !cpu);
    ++created_workers;
    *out = &worker_thread;
    return 0;
}

int kthread_stop(struct kthread *thread, int *result)
{
    assert(thread == &worker_thread && !result);
    ++stopped_workers;
    return fail_cleanup ? -EWOULDBLOCK : 0;
}
int kthread_destroy(struct kthread *thread) { assert(thread == &worker_thread); return 0; }

bool irq_platform_install(uint32_t gsi, bool level, bool active_low, void (*handler)(void *), void *context)
{
    assert(gsi == 33 && level && active_low && !live_irqs);
    interrupt_handler = handler;
    interrupt_context = context;
    ++live_irqs;
    return true;
}
void irq_platform_enable(bool enable)
{
    if (enable && reset_pending) {
        reset_pending = false;
        interrupt_handler(interrupt_context);
    }
}
void irq_platform_remove(void) { assert(live_irqs == 1); --live_irqs; }

bool cnl_gpio_init(struct cnl_gpio_irq *gpio, const uint64_t communities[4], uint16_t pin, bool active_low)
{
    assert(communities[0] == 0xfd000000 && communities[3] == 0xfd030000 && pin == 32 && active_low);
    gpio->regs = (void *)&gpio_controller;
    return true;
}
bool cnl_gpio_pending(const struct cnl_gpio_irq *gpio) { assert(gpio->regs); return true; }
void cnl_gpio_enable(struct cnl_gpio_irq *gpio, bool enable) { assert(gpio->regs); (void)enable; }
void cnl_gpio_stop(struct cnl_gpio_irq *gpio) { gpio->regs = NULL; }

int dw_i2c_init(struct dw_i2c *bus, void *registers, uint64_t base, uint16_t address, uint32_t speed)
{
    assert(registers == &controller && base == 0xfe000000 && address == 0x2c && speed == 400000);
    assert(live_claims == 1);
    bus->regs = registers;
    return 0;
}
void dw_i2c_stop(struct dw_i2c *bus)
{
    if (bus->regs) {
        ++stopped_buses;
        bus->regs = NULL;
    }
}

int hid_i2c_descriptor(struct hid_i2c *hid, struct dw_i2c *bus, uint16_t reg)
{
    assert(bus->regs && reg == 0x20);
    *hid = (struct hid_i2c){.bus = bus, .vendor = 0x06cb, .product = 0x7e92, .version = 0x100};
    return 0;
}
int hid_i2c_power(struct hid_i2c *hid, bool on)
{
    assert(hid->bus->regs);
    if (!on) ++power_offs;
    return 0;
}
int hid_i2c_reset(struct hid_i2c *hid)
{
    assert(hid->bus->regs);
    reset_pending = true;
    return 0;
}
int hid_i2c_read_input(struct hid_i2c *hid) { assert(hid->bus->regs); return 0; }
int hid_i2c_set_touchpad_mode(struct hid_i2c *hid) { (void)hid; abort(); }
int hid_i2c_setup(struct hid_i2c *hid)
{
    if (current_device->fail_reports) return -EPROTO;
    hid->layout = (struct hid_touch_layout){.slots = 5, .buttons = 1,
        .x = {.maximum = 4095, .resolution = 40}, .y = {.maximum = 2047, .resolution = 40}};
    hid->buttonpad = true;
    return 0;
}
enum hid_touch_result hid_touch_decode(const struct hid_touch_layout *layout, struct hid_touch_frame *frame,
                                       const uint8_t *data, size_t size, uint64_t now)
{ (void)layout; (void)frame; (void)data; (void)size; (void)now; abort(); }

int input_touchpad_register(const struct input_touchpad_info *info)
{
    ++registrations;
    if (current_device->fail_registration) return -EBUSY;
    registered = *info;
    return 0;
}
void input_touchpad_report(const struct input_touchpad_contact *contacts, uint32_t count, uint8_t buttons)
{ (void)contacts; (void)count; (void)buttons; abort(); }
int devtmpfs_refresh(void) { abort(); }
void devtmpfs_changed(void) {}
void sysfs_input_add_event(uint32_t kind) { (void)kind; abort(); }

void console_log(enum console_log_level level, const char *format, ...)
{
    (void)level;
    size_t used = strlen(logs);
    va_list args;
    va_start(args, format);
    int count = vsnprintf(logs + used, sizeof(logs) - used, format, args);
    va_end(args);
    assert(count >= 0 && (size_t)count < sizeof(logs) - used);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    namespace_root.hid = "PNP0A08";
    nodes[0] = (struct uacpi_namespace_node){.hid = "DELL086F", .cid = "PNP0C50",
        .present = true, .controller_id = 0xa369};
    node_count = 1;
    const char *test = argv[1];
    if (!strncmp(test, "DELL", 4) || !strcmp(test, "ACPI0C50")) nodes[0].hid = test;
    if (!strcmp(test, "ACPI0C50")) nodes[0].cid = "ACPI0C50";
    if (!strcmp(test, "hid-only")) {
        nodes[0].hid = "PNP0C50";
        nodes[0].cid = NULL;
    }
    if (!strcmp(test, "gpio")) nodes[0].gpio = true;
    if (!strcmp(test, "no-device")) nodes[0].present = false;
    if (!strcmp(test, "enumeration-error")) fail_enumeration = true;
    if (!strcmp(test, "next-candidate") || !strcmp(test, "cleanup-failure")) {
        nodes[1] = nodes[0];
        node_count = 2;
        nodes[0].fail_reports = !strcmp(test, "next-candidate");
        nodes[0].fail_registration = !strcmp(test, "cleanup-failure");
        fail_cleanup = nodes[0].fail_registration;
    }
    if (!strcmp(test, "inactive") || !strcmp(test, "blocked-device")) {
        nodes[2] = nodes[1] = nodes[0];
        node_count = 3;
        nodes[2].hid = "SYNA2393";
        if (!strcmp(test, "inactive")) {
            nodes[0].present = false;
            nodes[1].controller_id = 0xffff;
        } else {
            nodes[0].hid = "CHPN0001";
            nodes[1].hid = "IDEA5002";
        }
    }

    i2c_touchpad_probe();
    if (fail_enumeration || !strcmp(test, "no-device")) {
        assert(!registrations && !claims && !live_irqs && logs[0]);
    } else if (fail_cleanup) {
        assert(callbacks == 1 && registrations == 1 && live_claims == 1 && live_irqs == 1);
        assert(created_workers == 1 && stopped_workers == 1 && !stopped_buses && !power_offs);
    } else {
        assert(registrations == 1 && registered.id.bustype == BUS_I2C && registered.slots == 5);
        assert(registered.id.vendor == 0x06cb && registered.id.product == 0x7e92 && registered.buttonpad);
        char expected_name[48], expected_phys[48];
        snprintf(expected_name, sizeof(expected_name), "%s Touchpad", current_device->hid);
        snprintf(expected_phys, sizeof(expected_phys), "i2c-%s:00/input0", current_device->hid);
        assert(!strcmp(registered.name, expected_name) && !strcmp(registered.phys, expected_phys));
        assert(strstr(logs, current_device->hid));
        unsigned previous_claims = claims;
        i2c_touchpad_probe();
        assert(claims == previous_claims && registrations == 1);
        if (!strcmp(test, "next-candidate")) assert(callbacks == 2 && releases == 1 && power_offs == 1);
        i2c_touchpad_stop();
        assert(!live_claims && !live_irqs && releases == claims && stopped_buses == claims);
        assert(power_offs == claims && created_workers == stopped_workers);
    }
    printf("PASS HID-over-I2C ACPI discovery %s\n", test);
    return 0;
}
