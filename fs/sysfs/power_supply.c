/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <reliefnt/netlink.h>
#include <reliefnt/power_supply.h>
#include <reliefnt/text_stream.h>
#include "internal.h"

#define SUPPLY_CLASS "/sys/class/power_supply"
#define SUPPLY_DEVPATH "/devices/virtual/power_supply"
#define SUPPLY_DEVICES "/sys" SUPPLY_DEVPATH

static const char *const property_names[SUPPLY_PROPERTY_COUNT] = {
    [SUPPLY_TYPE] = "type",
    [SUPPLY_PRESENT] = "present",
    [SUPPLY_STATUS] = "status",
    [SUPPLY_ONLINE] = "online",
    [SUPPLY_CAPACITY] = "capacity",
    [SUPPLY_CAPACITY_LEVEL] = "capacity_level",
    [SUPPLY_ENERGY_NOW] = "energy_now",
    [SUPPLY_ENERGY_FULL] = "energy_full",
    [SUPPLY_ENERGY_FULL_DESIGN] = "energy_full_design",
    [SUPPLY_POWER_NOW] = "power_now",
    [SUPPLY_CHARGE_NOW] = "charge_now",
    [SUPPLY_CHARGE_FULL] = "charge_full",
    [SUPPLY_CHARGE_FULL_DESIGN] = "charge_full_design",
    [SUPPLY_CURRENT_NOW] = "current_now",
    [SUPPLY_VOLTAGE_NOW] = "voltage_now",
    [SUPPLY_VOLTAGE_MIN_DESIGN] = "voltage_min_design",
};

static void supply_path(char out[RELIEFOS_FS_PATH_LEN], const char *base, const char *name,
                        const char *attribute)
{
    struct text_stream text = {.buffer = out, .capacity = RELIEFOS_FS_PATH_LEN - 1};
    text_string(&text, base);
    text_string(&text, "/");
    text_string(&text, name);
    if (attribute) {
        text_string(&text, "/");
        text_string(&text, attribute);
    }
    out[text.written] = 0;
}

static void property_value(const struct power_supply *supply, uint32_t property,
                           struct text_stream *stream)
{
    static const char *const statuses[] = {
        "Unknown", "Charging", "Discharging", "Not charging", "Full",
    };
    static const char *const levels[] = {"Normal", "Critical", "Full"};
    uint64_t value = supply->value[property];
    switch (property) {
    case SUPPLY_TYPE:
        text_string(stream, supply->battery ? "Battery" : "Mains");
        break;
    case SUPPLY_STATUS:
        text_string(stream, statuses[value]);
        break;
    case SUPPLY_CAPACITY_LEVEL:
        text_string(stream, levels[value]);
        break;
    default:
        text_unsigned(stream, value);
        break;
    }
}

static void supply_uevent(const struct power_supply *supply, struct text_stream *stream,
                          char separator)
{
    text_string(stream, "POWER_SUPPLY_NAME=");
    text_string(stream, supply->name);
    text_bytes(stream, &separator, 1);
    for (uint32_t property = 0; property < SUPPLY_PROPERTY_COUNT; ++property) {
        if (!(supply->valid & SUPPLY_BIT(property)))
            continue;
        text_string(stream, "POWER_SUPPLY_");
        for (const char *p = property_names[property]; *p; ++p) {
            char character = *p >= 'a' && *p <= 'z' ? *p - 'a' + 'A' : *p;
            text_bytes(stream, &character, 1);
        }
        text_string(stream, "=");
        property_value(supply, property, stream);
        text_bytes(stream, &separator, 1);
    }
}

int sysfs_power_supplies(sys_visit visit, void *context)
{
    struct sys_node node = {.path = SUPPLY_CLASS, .attr = A_DIR};
    int rc = visit(&node, context);
    uint32_t i = 0;
    const struct power_supply *supply;
    if (rc || !(supply = power_supply_next(&i)))
        return rc;
    node.path = SUPPLY_DEVICES;
    if ((rc = visit(&node, context)))
        return rc;

    for (; supply; ++i, supply = power_supply_next(&i)) {
        char path[RELIEFOS_FS_PATH_LEN], target[RELIEFOS_FS_PATH_LEN];
        node = (struct sys_node){.path = path, .attr = A_LINK, .target = target};
        supply_path(path, SUPPLY_CLASS, supply->name, NULL);
        supply_path(target, "../.." SUPPLY_DEVPATH, supply->name, NULL);
        if ((rc = visit(&node, context)))
            return rc;
        supply_path(path, SUPPLY_DEVICES, supply->name, NULL);
        node.attr = A_DIR;
        if ((rc = visit(&node, context)))
            return rc;
        supply_path(path, SUPPLY_DEVICES, supply->name, "subsystem");
        node.attr = A_LINK;
        node.target = "../../../../class/power_supply";
        if ((rc = visit(&node, context)))
            return rc;
        supply_path(path, SUPPLY_DEVICES, supply->name, "uevent");
        node.attr = A_POWER_SUPPLY;
        node.index = i;
        node.value = SUPPLY_PROPERTY_COUNT;
        if ((rc = visit(&node, context)))
            return rc;
        for (uint32_t property = 0; property < SUPPLY_PROPERTY_COUNT; ++property) {
            if (!(supply->supported & SUPPLY_BIT(property)))
                continue;
            supply_path(path, SUPPLY_DEVICES, supply->name, property_names[property]);
            node.attr = supply->valid & SUPPLY_BIT(property) ? A_POWER_SUPPLY : A_ERROR;
            node.value = node.attr == A_POWER_SUPPLY ? property : ENODEV;
            if ((rc = visit(&node, context)))
                return rc;
        }
    }
    return 0;
}

void sysfs_power_supply_value(const struct sys_node *node, struct text_stream *stream)
{
    const struct power_supply *supply = power_supply_get(node->index);
    if (node->value == SUPPLY_PROPERTY_COUNT) {
        supply_uevent(supply, stream, '\n');
        return;
    }
    property_value(supply, node->value, stream);
    text_string(stream, "\n");
}

void sysfs_power_supply_event(const struct power_supply *supply, const char *action)
{
    char path[RELIEFOS_FS_PATH_LEN], properties[512];
    struct text_stream text = {.buffer = properties, .capacity = sizeof(properties)};
    supply_path(path, SUPPLY_DEVPATH, supply->name, NULL);
    supply_uevent(supply, &text, 0);
    if (text.written == text.position)
        netlink_uevent_device(action, path, "power_supply", properties, text.written);
}
