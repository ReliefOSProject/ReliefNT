/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/acpi_platform.h>
#include <reliefnt/console.h>
#include <reliefnt/i2c_touchpad.h>
#include <reliefnt/kthread.h>
#include <reliefnt/lock.h>
#include <reliefnt/power_supply.h>
#include <reliefnt/power.h>
#include <reliefnt/time.h>
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/utilities.h>
#include "internal.h"

#define SUPPLY_MAX 16u
#define ACPI_BATTERY_UNKNOWN UINT32_MAX
#define ACPI_BATTERY_DISCHARGING 1u
#define ACPI_BATTERY_CHARGING 2u
#define ACPI_BATTERY_CRITICAL 4u
#define ACPI_BATTERY_LIMITING 8u
#define BATTERY_INFO_INTERVAL (60u * RELIEFNT_TICK_HZ)
#define SUPPLY_POLL_INTERVAL (3u * RELIEFNT_TICK_HZ)
#define BATTERY_COMMON (SUPPLY_BIT(SUPPLY_TYPE) | SUPPLY_BIT(SUPPLY_PRESENT) | \
    SUPPLY_BIT(SUPPLY_STATUS) | SUPPLY_BIT(SUPPLY_CAPACITY) | SUPPLY_BIT(SUPPLY_CAPACITY_LEVEL) | \
    SUPPLY_BIT(SUPPLY_VOLTAGE_NOW) | SUPPLY_BIT(SUPPLY_VOLTAGE_MIN_DESIGN))
#define BATTERY_ENERGY (SUPPLY_BIT(SUPPLY_ENERGY_NOW) | SUPPLY_BIT(SUPPLY_ENERGY_FULL) | \
    SUPPLY_BIT(SUPPLY_ENERGY_FULL_DESIGN) | SUPPLY_BIT(SUPPLY_POWER_NOW))
#define BATTERY_CHARGE (SUPPLY_BIT(SUPPLY_CHARGE_NOW) | SUPPLY_BIT(SUPPLY_CHARGE_FULL) | \
    SUPPLY_BIT(SUPPLY_CHARGE_FULL_DESIGN) | SUPPLY_BIT(SUPPLY_CURRENT_NOW))

struct battery_info {
    uint32_t unit, design, full, voltage;
};

struct acpi_supply {
    uacpi_namespace_node *node;
    struct power_supply current;
    struct battery_info info;
    uint64_t next_info;
    bool registered;
};

static struct acpi_supply supplies[SUPPLY_MAX];
static struct kthread *power_thread;
static unsigned count, published_limit;
static bool refresh_requested;

void acpi_power_wake(void)
{
    if (power_thread)
        kthread_wake(power_thread);
}

const struct power_supply *power_supply_get(uint32_t index)
{
    return index < published_limit && supplies[index].registered ? &supplies[index].current : NULL;
}

const struct power_supply *power_supply_next(uint32_t *index)
{
    while (*index < published_limit) {
        const struct power_supply *supply = power_supply_get(*index);
        if (supply)
            return supply;
        ++*index;
    }
    return NULL;
}

static void put(struct power_supply *sample, enum power_supply_property property, uint64_t value)
{
    sample->valid |= SUPPLY_BIT(property);
    sample->value[property] = value;
}

static void put_milli(struct power_supply *sample, enum power_supply_property property,
                       uint32_t value)
{
    if (value != ACPI_BATTERY_UNKNOWN)
        put(sample, property, (uint64_t)value * 1000u);
}

/* Package members are borrowed from the evaluated object until its final unref. */
static bool read_words(uacpi_namespace_node *node, const char *name, unsigned first,
                       unsigned count, unsigned minimum_length, uint32_t *words)
{
    uacpi_object *result;
    if (uacpi_eval_simple_typed(node, name, UACPI_OBJECT_PACKAGE_BIT, &result) != UACPI_STATUS_OK)
        return false;
    uacpi_object_array array;
    bool valid = uacpi_object_get_package(result, &array) == UACPI_STATUS_OK &&
                 array.count >= minimum_length;
    for (unsigned i = 0; valid && i < count; ++i) {
        uint64_t number;
        valid = uacpi_object_get_integer(array.objects[first + i], &number) == UACPI_STATUS_OK &&
                (number <= UINT32_MAX || number == UINT64_MAX);
        if (valid)
            words[i] = number;
    }
    uacpi_object_unref(result);
    return valid;
}

static void read_battery_info(struct acpi_supply *device)
{
    uint32_t words[5];
    bool valid = read_words(device->node, "_BIX", 1, 5, 20, words) && words[0] <= 1;
    if (!valid)
        valid = read_words(device->node, "_BIF", 0, 5, 13, words) && words[0] <= 1;
    if (valid) {
        device->info = (struct battery_info){words[0], words[1], words[2], words[4]};
        device->next_info = time_ticks() + BATTERY_INFO_INTERVAL;
    }
}

static bool valid_capacity(uint32_t capacity)
{
    return capacity && capacity != ACPI_BATTERY_UNKNOWN;
}

static void read_battery(struct acpi_supply *device, struct power_supply *sample, bool on_mains)
{
    uint32_t sta;
    if (uacpi_eval_sta(device->node, &sta) != UACPI_STATUS_OK)
        return;
    bool present = !!(sta & ACPI_STA_RESULT_DEVICE_BATTERY_PRESENT);
    put(sample, SUPPLY_PRESENT, present);
    if (!present) {
        device->info.unit = ACPI_BATTERY_UNKNOWN;
        device->next_info = 0;
        return;
    }
    if (time_ticks() >= device->next_info)
        read_battery_info(device);

    const struct battery_info *info = &device->info;
    uint32_t words[4];
    bool state_valid = read_words(device->node, "_BST", 0, 4, 4, words);
    uint32_t state = state_valid ? words[0] : ACPI_BATTERY_UNKNOWN;
    uint32_t rate = state_valid ? words[1] : ACPI_BATTERY_UNKNOWN;
    uint32_t remaining = state_valid ? words[2] : ACPI_BATTERY_UNKNOWN;
    uint32_t voltage = state_valid ? words[3] : ACPI_BATTERY_UNKNOWN;

    uint32_t full = valid_capacity(info->full) ? info->full : info->design;
    bool charged = !state && remaining != ACPI_BATTERY_UNKNOWN && remaining &&
                   (remaining == info->full || (valid_capacity(info->design) && remaining >= info->design));
    enum power_supply_status status = SUPPLY_STATUS_UNKNOWN;
    if (state != ACPI_BATTERY_UNKNOWN) {
        if (state & ACPI_BATTERY_DISCHARGING)
            status = on_mains && !rate ? SUPPLY_STATUS_NOT_CHARGING : SUPPLY_STATUS_DISCHARGING;
        else if (state & ACPI_BATTERY_CHARGING)
            status = SUPPLY_STATUS_CHARGING;
        else if (state & ACPI_BATTERY_LIMITING)
            status = SUPPLY_STATUS_NOT_CHARGING;
        else
            status = charged ? SUPPLY_STATUS_FULL : SUPPLY_STATUS_NOT_CHARGING;
        enum power_supply_capacity_level level = SUPPLY_CAPACITY_NORMAL;
        if (state & ACPI_BATTERY_CRITICAL)
            level = SUPPLY_CAPACITY_CRITICAL;
        else if (charged)
            level = SUPPLY_CAPACITY_FULL;
        put(sample, SUPPLY_CAPACITY_LEVEL, level);
    }
    put(sample, SUPPLY_STATUS, status);
    if (remaining != ACPI_BATTERY_UNKNOWN && valid_capacity(full))
        put(sample, SUPPLY_CAPACITY, remaining >= full ? 100 : (uint64_t)remaining * 100u / full);

    put_milli(sample, SUPPLY_VOLTAGE_NOW, voltage);
    if (info->unit == ACPI_BATTERY_UNKNOWN)
        return;
    sample->supported = BATTERY_COMMON | (info->unit ? BATTERY_CHARGE : BATTERY_ENERGY);
    put_milli(sample, SUPPLY_VOLTAGE_MIN_DESIGN, info->voltage);
    if (info->unit == 0) {
        if (valid_capacity(info->design))
            put_milli(sample, SUPPLY_ENERGY_FULL_DESIGN, info->design);
        if (valid_capacity(info->full))
            put_milli(sample, SUPPLY_ENERGY_FULL, info->full);
        put_milli(sample, SUPPLY_ENERGY_NOW, remaining);
        put_milli(sample, SUPPLY_POWER_NOW, rate);
    } else {
        if (valid_capacity(info->design))
            put_milli(sample, SUPPLY_CHARGE_FULL_DESIGN, info->design);
        if (valid_capacity(info->full))
            put_milli(sample, SUPPLY_CHARGE_FULL, info->full);
        put_milli(sample, SUPPLY_CHARGE_NOW, remaining);
        put_milli(sample, SUPPLY_CURRENT_NOW, rate);
    }
}

static void publish(unsigned index, const struct power_supply *sample)
{
    struct acpi_supply *device = &supplies[index];
    struct power_supply *current = &device->current;
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    bool was_registered = device->registered;
    bool registered = was_registered;
    if (sample->battery && (sample->valid & SUPPLY_BIT(SUPPLY_PRESENT)))
        registered = sample->value[SUPPLY_PRESENT] != 0;
    if (!sample->battery && (sample->valid & SUPPLY_BIT(SUPPLY_ONLINE)))
        registered = true;
    bool changed = current->supported != sample->supported || current->valid != sample->valid ||
        __builtin_memcmp(current->value, sample->value, sizeof(sample->value));
    device->registered = registered;
    if (changed)
        *current = *sample;
    if (index >= published_limit)
        published_limit = index + 1;
    if (registered != was_registered)
        sysfs_power_supply_event(current, registered ? "add" : "remove");
    else if (registered && changed)
        sysfs_power_supply_event(current, "change");
    kernel_execution_unlock_irqrestore(flags);
}

static void refresh(void)
{
    bool on_mains = false;
    for (unsigned i = 0; i < count; ++i) {
        struct acpi_supply *device = &supplies[i];
        struct power_supply sample = {
            .battery = device->current.battery,
            .supported = device->current.supported,
            .valid = SUPPLY_BIT(SUPPLY_TYPE),
        };
        __builtin_memcpy(sample.name, device->current.name, sizeof(sample.name));
        if (sample.battery) {
            read_battery(device, &sample, on_mains);
        } else {
            uint64_t online;
            if (uacpi_eval_simple_integer(device->node, "_PSR", &online) == UACPI_STATUS_OK &&
                online <= 1) {
                put(&sample, SUPPLY_ONLINE, online);
                on_mains |= (bool)online;
            }
        }
        publish(i, &sample);
    }
}

static uacpi_status notify(uacpi_handle context, uacpi_namespace_node *node, uacpi_u64 value)
{
    (void)node;
    struct acpi_supply *supply = context;
    if (supply->current.battery && value == 0x81)
        supply->next_info = 0;
    refresh_requested = true;
    return UACPI_STATUS_OK;
}

static bool name_in_use(const char *name)
{
    for (unsigned i = 0; i < count; ++i)
        if (!__builtin_strcmp(name, supplies[i].current.name))
            return true;
    return false;
}

static uacpi_iteration_decision discover(void *battery, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    if (count == SUPPLY_MAX)
        return UACPI_ITERATION_DECISION_BREAK;
    struct acpi_supply *supply = &supplies[count];
    supply->node = node;
    supply->current.battery = battery != NULL;
    supply->current.supported = battery ? BATTERY_COMMON :
                                         SUPPLY_BIT(SUPPLY_TYPE) | SUPPLY_BIT(SUPPLY_ONLINE);
    supply->info = (struct battery_info){.unit = ACPI_BATTERY_UNKNOWN,
        .design = ACPI_BATTERY_UNKNOWN, .full = ACPI_BATTERY_UNKNOWN};
    /* NameSegs are firmware names. Pick a distinct class name if two
     * devices live under different scopes but have the same NameSeg. */
    uacpi_object_name name = uacpi_namespace_node_name(node);
    char *target = supply->current.name;
    __builtin_memcpy(target, name.text, sizeof(name.text));
    /* ACPI encodes short names with trailing underscores, e.g. AC0_. */
    size_t length = sizeof(name.text);
    while (length > 1 && target[length - 1] == '_')
        target[--length] = 0;
    if (name_in_use(target)) {
        static const char digits[] = "0123456789ABCDEF";
        target[length] = '-';
        for (unsigned suffix = 0; suffix < SUPPLY_MAX; ++suffix) {
            target[length + 1] = digits[suffix];
            if (!name_in_use(target))
                break;
        }
    }
    ++count;
    uacpi_install_notify_handler(node, notify, supply);
    return UACPI_ITERATION_DECISION_CONTINUE;
}

static int power_worker(void *context)
{
    (void)context;
    uacpi_status error = uacpi_initialize(UACPI_FLAG_BAD_CSUM_FATAL | UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL);
    if (error == UACPI_STATUS_OK) {
        acpi_ec_probe_boot();
        error = uacpi_namespace_load();
    }
    if (error == UACPI_STATUS_OK) {
        if (irq_acpi_uses_ioapic())
            uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC);
        acpi_ec_install();
        error = uacpi_namespace_initialize();
    }
    if (error != UACPI_STATUS_OK) {
        power_sleep_set_available(false);
        console_warn("[acpi] power supply initialization failed: %s\n", uacpi_status_to_string(error));
        return -1;
    }

    /* Register mains adapters first so a zero-rate battery can distinguish
     * charging inhibition on external power from genuine discharging. */
    uacpi_find_devices("ACPI0003", discover, NULL);
    uacpi_find_devices("PNP0C0A", discover, supplies);
    error = uacpi_finalize_gpe_initialization();
    if (error != UACPI_STATUS_OK)
        console_warn("[acpi] unable to enable firmware GPEs: %s\n", uacpi_status_to_string(error));
    power_sleep_set_available(true);
    refresh();
    console_info("[acpi] AC adapter and battery nodes=%u\n", count);
#ifdef CONFIG_DELL_G3_I2C_TOUCHPAD
    i2c_touchpad_probe();
#endif
    uint64_t next_refresh = time_ticks() + SUPPLY_POLL_INTERVAL;
    while (!kthread_should_stop()) {
        acpi_ec_service();
        acpi_run_deferred();
        if (power_sleep_service())
            continue;
        uint64_t now = time_ticks();
        if (count && (refresh_requested || now >= next_refresh)) {
            refresh_requested = false;
            refresh();
            next_refresh = time_ticks() + SUPPLY_POLL_INTERVAL;
        }
        uint64_t next = count ? next_refresh : UINT64_MAX;
        uint64_t next_ec_check = time_ticks() + RELIEFNT_TICK_HZ / 5u;
        if (acpi_ec_present() && next_ec_check < next)
            next = next_ec_check;
        if (kthread_sleep_until(next))
            break;
    }
#ifdef CONFIG_DELL_G3_I2C_TOUCHPAD
    i2c_touchpad_stop();
#endif
    power_sleep_set_available(false);
    uacpi_state_reset();
    return 0;
}

void power_supply_start(void)
{
    if (!power_acpi_rsdp_address())
        return;
    if (kthread_create(power_worker, NULL, "acpi-power", NULL, 0, &power_thread)) {
        console_warn("[acpi] unable to start power supply worker\n");
        return;
    }
    kthread_wake(power_thread);
}
