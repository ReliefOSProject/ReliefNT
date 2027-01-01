/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_POWER_SUPPLY_H
#define RELIEFNT_POWER_SUPPLY_H

#include <reliefnt/types.h>

enum power_supply_property {
    SUPPLY_TYPE,
    SUPPLY_PRESENT,
    SUPPLY_STATUS,
    SUPPLY_ONLINE,
    SUPPLY_CAPACITY,
    SUPPLY_CAPACITY_LEVEL,
    SUPPLY_ENERGY_NOW,
    SUPPLY_ENERGY_FULL,
    SUPPLY_ENERGY_FULL_DESIGN,
    SUPPLY_POWER_NOW,
    SUPPLY_CHARGE_NOW,
    SUPPLY_CHARGE_FULL,
    SUPPLY_CHARGE_FULL_DESIGN,
    SUPPLY_CURRENT_NOW,
    SUPPLY_VOLTAGE_NOW,
    SUPPLY_VOLTAGE_MIN_DESIGN,
    SUPPLY_PROPERTY_COUNT,
};

enum power_supply_status {
    SUPPLY_STATUS_UNKNOWN, SUPPLY_STATUS_CHARGING, SUPPLY_STATUS_DISCHARGING,
    SUPPLY_STATUS_NOT_CHARGING, SUPPLY_STATUS_FULL,
};

enum power_supply_capacity_level {
    SUPPLY_CAPACITY_NORMAL, SUPPLY_CAPACITY_CRITICAL, SUPPLY_CAPACITY_FULL,
};

struct power_supply {
    char name[8];
    bool battery;
    uint32_t supported;
    uint32_t valid;
    uint64_t value[SUPPLY_PROPERTY_COUNT];
};

#define SUPPLY_BIT(property) (1u << (property))

#ifdef CONFIG_ACPI_LAPTOP_POWER
void power_supply_start(void);
/* Wake the ACPI service thread after an SCI or a power-management request. */
void acpi_power_wake(void);
/* Borrow one immutable snapshot for the duration of the execution transaction. */
const struct power_supply *power_supply_get(uint32_t index);
/* Set index to the next published slot at or above its input value. */
const struct power_supply *power_supply_next(uint32_t *index);
void sysfs_power_supply_event(const struct power_supply *supply, const char *action);
#else
static inline void power_supply_start(void) {}
static inline void acpi_power_wake(void) {}
#endif

#endif
