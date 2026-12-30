/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/kstrtox.h>
#include <linux/power_supply.h>
#include <linux/string.h>
#include <linux/jiffies.h>

#define ACPI_BATTERY_VALUE_UNKNOWN UINT32_MAX
#define ACPI_BATTERY_STATE_DISCHARGING 1
#define ACPI_BATTERY_STATE_CHARGING 2
#define ACPI_BATTERY_STATE_CRITICAL 4
#define ACPI_BATTERY_STATE_CHARGE_LIMITING 8
#define ACPI_BATTERY_NOTIFY_STATUS 0x80
#define ACPI_BATTERY_NOTIFY_INFO 0x81

struct acpi_battery {
    struct acpi_device *device;
    struct power_supply *bat;
    struct power_supply_desc bat_desc;
    struct mutex lock, sysfs_lock;
    unsigned long update_time;
    u32 state, rate_now, capacity_now, voltage_now;
    u32 power_unit, design_capacity, full_charge_capacity, design_voltage;
    u32 design_capacity_warning, cycle_count, alarm;
    bool alarm_supported, state_valid;
    char model_number[64], serial_number[64], type[32], oem_info[64];
    enum power_supply_property properties[15];
};

static bool capacity_valid(u32 value)
{
    return value && value != ACPI_BATTERY_VALUE_UNKNOWN;
}

static int acpi_battery_technology(const struct acpi_battery *bat)
{
    if (!strcasecmp(bat->type, "NiCd")) return POWER_SUPPLY_TECHNOLOGY_NiCd;
    if (!strcasecmp(bat->type, "NiMH")) return POWER_SUPPLY_TECHNOLOGY_NiMH;
    if (!strncasecmp(bat->type, "LION", 4) || !strncasecmp(bat->type, "LI-ION", 6))
        return POWER_SUPPLY_TECHNOLOGY_LION;
    if (!strcasecmp(bat->type, "LiP")) return POWER_SUPPLY_TECHNOLOGY_LIPO;
    return POWER_SUPPLY_TECHNOLOGY_UNKNOWN;
}

static bool acpi_battery_is_charged(const struct acpi_battery *bat)
{
    return !bat->state && capacity_valid(bat->capacity_now) &&
           (bat->capacity_now == bat->full_charge_capacity || bat->capacity_now >= bat->design_capacity);
}

static u32 battery_integer(const union acpi_object *obj)
{
    if (obj->type != ACPI_TYPE_INTEGER || obj->integer.value > UINT32_MAX)
        return ACPI_BATTERY_VALUE_UNKNOWN;
    return obj->integer.value;
}

static void battery_string(const union acpi_object *obj, char *dst, size_t size)
{
    const void *ptr;
    size_t bytes;
    dst[0] = '\0';
    if (obj->type == ACPI_TYPE_STRING) {
        ptr = obj->string.pointer;
        bytes = obj->string.length;
    } else if (obj->type == ACPI_TYPE_BUFFER) {
        ptr = obj->buffer.pointer;
        bytes = obj->buffer.length;
    } else if (obj->type == ACPI_TYPE_INTEGER) {
        ptr = &obj->integer.value;
        bytes = sizeof(obj->integer.value);
    } else return;
    if (bytes >= size) bytes = size - 1;
    if (bytes) memcpy(dst, ptr, bytes);
    dst[bytes] = '\0';
}

static int acpi_battery_read_info(struct acpi_battery *bat, bool extended)
{
    struct acpi_buffer buf = { .length = ACPI_ALLOCATE_BUFFER };
    if (ACPI_FAILURE(acpi_evaluate_object_typed(bat->device->handle, extended ? "_BIX" : "_BIF",
                                                NULL, &buf, ACPI_TYPE_PACKAGE))) return -ENODEV;
    union acpi_object *obj = buf.pointer;
    int rc = -EIO;
    if (obj->package.count < (extended ? 20u : 13u)) goto out;
    union acpi_object *fields = obj->package.elements;
    union acpi_object *info = fields + extended;
    u32 unit = battery_integer(info);
    if (unit > 1) goto out;
    bat->power_unit = unit;
    bat->design_capacity = battery_integer(info + 1);
    bat->full_charge_capacity = battery_integer(info + 2);
    bat->design_voltage = battery_integer(info + 4);
    bat->design_capacity_warning = battery_integer(info + 5);
    bat->cycle_count = extended ? battery_integer(fields + 8) : 0;
    union acpi_object *strings = fields + (extended ? 16 : 9);
    battery_string(strings, bat->model_number, sizeof(bat->model_number));
    battery_string(strings + 1, bat->serial_number, sizeof(bat->serial_number));
    battery_string(strings + 2, bat->type, sizeof(bat->type));
    battery_string(strings + 3, bat->oem_info, sizeof(bat->oem_info));
    rc = 0;
out:
    ACPI_FREE(buf.pointer);
    return rc;
}

static int acpi_battery_get_state(struct acpi_battery *bat)
{
    if (bat->state_valid && time_before(jiffies, bat->update_time + msecs_to_jiffies(1000)))
        return 0;
    struct acpi_buffer buf = { .length = ACPI_ALLOCATE_BUFFER };
    if (ACPI_FAILURE(acpi_evaluate_object_typed(bat->device->handle, "_BST", NULL, &buf,
                                                ACPI_TYPE_PACKAGE))) return -ENODEV;
    union acpi_object *obj = buf.pointer;
    int rc = -EIO;
    if (obj->package.count >= 4) {
        union acpi_object *fields = obj->package.elements;
        bat->state = battery_integer(fields);
        bat->rate_now = battery_integer(fields + 1);
        bat->capacity_now = battery_integer(fields + 2);
        bat->voltage_now = battery_integer(fields + 3);
        bat->update_time = jiffies;
        bat->state_valid = true;
        rc = 0;
    }
    ACPI_FREE(buf.pointer);
    return rc;
}

static int battery_milli(u32 raw, union power_supply_propval *val)
{
    if (raw == ACPI_BATTERY_VALUE_UNKNOWN) return -ENODEV;
    if (raw > INT32_MAX / 1000) return -ERANGE;
    val->intval = raw * 1000;
    return 0;
}

static int battery_property_locked(struct acpi_battery *bat, enum power_supply_property prop,
                                   union power_supply_propval *val)
{
    if (prop == POWER_SUPPLY_PROP_PRESENT) {
        val->intval = bat->device->status.battery_present;
        return 0;
    }
    if (!bat->device->status.battery_present) return -ENODEV;
    int rc = acpi_battery_get_state(bat);
    if (rc && !bat->state_valid) return rc;
    switch (prop) {
    case POWER_SUPPLY_PROP_STATUS:
        if (bat->state & ACPI_BATTERY_STATE_DISCHARGING)
            val->intval = !bat->rate_now && power_supply_is_system_supplied() ?
                          POWER_SUPPLY_STATUS_NOT_CHARGING : POWER_SUPPLY_STATUS_DISCHARGING;
        else if (bat->state & ACPI_BATTERY_STATE_CHARGING)
            val->intval = POWER_SUPPLY_STATUS_CHARGING;
        else
            val->intval = acpi_battery_is_charged(bat) ? POWER_SUPPLY_STATUS_FULL :
                                                        POWER_SUPPLY_STATUS_NOT_CHARGING;
        break;
    case POWER_SUPPLY_PROP_CAPACITY_LEVEL:
        if (bat->state & ACPI_BATTERY_STATE_CRITICAL) val->intval = POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL;
        else if (bat->alarm_supported && bat->capacity_now <= bat->alarm) val->intval = POWER_SUPPLY_CAPACITY_LEVEL_LOW;
        else if (acpi_battery_is_charged(bat)) val->intval = POWER_SUPPLY_CAPACITY_LEVEL_FULL;
        else val->intval = POWER_SUPPLY_CAPACITY_LEVEL_NORMAL;
        break;
    case POWER_SUPPLY_PROP_CAPACITY: {
        u32 full = capacity_valid(bat->full_charge_capacity) ? bat->full_charge_capacity : bat->design_capacity;
        if (!capacity_valid(full) || bat->capacity_now == ACPI_BATTERY_VALUE_UNKNOWN) return -ENODEV;
        val->intval = (u64)bat->capacity_now * 100 / full;
        break;
    }
    case POWER_SUPPLY_PROP_TECHNOLOGY: val->intval = acpi_battery_technology(bat); break;
    case POWER_SUPPLY_PROP_CYCLE_COUNT: val->intval = bat->cycle_count; break;
    case POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN: return battery_milli(bat->design_voltage, val);
    case POWER_SUPPLY_PROP_VOLTAGE_NOW: return battery_milli(bat->voltage_now, val);
    case POWER_SUPPLY_PROP_CURRENT_NOW:
    case POWER_SUPPLY_PROP_POWER_NOW: return battery_milli(bat->rate_now, val);
    case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
    case POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN:
        return capacity_valid(bat->design_capacity) ? battery_milli(bat->design_capacity, val) : -ENODEV;
    case POWER_SUPPLY_PROP_CHARGE_FULL:
    case POWER_SUPPLY_PROP_ENERGY_FULL:
        return capacity_valid(bat->full_charge_capacity) ? battery_milli(bat->full_charge_capacity, val) : -ENODEV;
    case POWER_SUPPLY_PROP_CHARGE_NOW:
    case POWER_SUPPLY_PROP_ENERGY_NOW: return battery_milli(bat->capacity_now, val);
    case POWER_SUPPLY_PROP_MODEL_NAME: val->strval = bat->model_number; break;
    case POWER_SUPPLY_PROP_MANUFACTURER: val->strval = bat->oem_info; break;
    case POWER_SUPPLY_PROP_SERIAL_NUMBER: val->strval = bat->serial_number; break;
    default: return -EINVAL;
    }
    return 0;
}

static int acpi_battery_get_property(struct power_supply *psy, enum power_supply_property prop,
                                     union power_supply_propval *val)
{
    struct acpi_battery *bat = power_supply_get_drvdata(psy);
    mutex_lock(&bat->lock);
    int rc = battery_property_locked(bat, prop, val);
    mutex_unlock(&bat->lock);
    return rc;
}

static ssize_t alarm_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    (void)attr;
    struct acpi_battery *bat = power_supply_get_drvdata(dev_get_drvdata(dev));
    return sysfs_emit(buf, "%llu\n", (unsigned long long)bat->alarm * 1000);
}

static ssize_t alarm_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    (void)attr;
    struct acpi_battery *bat = power_supply_get_drvdata(dev_get_drvdata(dev));
    unsigned long long value;
    int rc = kstrtoull(buf, 0, &value);
    if (rc) return rc;
    value /= 1000;
    if (value >= UINT32_MAX) return -ERANGE;
    mutex_lock(&bat->lock);
    if (ACPI_FAILURE(acpi_execute_simple_method(bat->device->handle, "_BTP", value)))
        rc = -ENODEV;
    else
        bat->alarm = value;
    mutex_unlock(&bat->lock);
    return rc ? rc : (ssize_t)count;
}
static DEVICE_ATTR_RW(alarm);
static struct attribute *battery_attrs[] = { &dev_attr_alarm.attr, NULL };
ATTRIBUTE_GROUPS(battery);

static int acpi_battery_register(struct acpi_battery *bat)
{
    struct acpi_device *adev = bat->device;
    enum power_supply_property *p = bat->properties;
    bool charge = bat->power_unit != 0;
    *p++ = POWER_SUPPLY_PROP_STATUS;
    *p++ = POWER_SUPPLY_PROP_PRESENT;
    *p++ = POWER_SUPPLY_PROP_TECHNOLOGY;
    *p++ = POWER_SUPPLY_PROP_CYCLE_COUNT;
    *p++ = POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN;
    *p++ = POWER_SUPPLY_PROP_VOLTAGE_NOW;
    *p++ = charge ? POWER_SUPPLY_PROP_CURRENT_NOW : POWER_SUPPLY_PROP_POWER_NOW;
    if (capacity_valid(bat->design_capacity) || capacity_valid(bat->full_charge_capacity)) {
        *p++ = charge ? POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN : POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN;
        *p++ = charge ? POWER_SUPPLY_PROP_CHARGE_FULL : POWER_SUPPLY_PROP_ENERGY_FULL;
        *p++ = POWER_SUPPLY_PROP_CAPACITY;
        *p++ = POWER_SUPPLY_PROP_CAPACITY_LEVEL;
    }
    *p++ = charge ? POWER_SUPPLY_PROP_CHARGE_NOW : POWER_SUPPLY_PROP_ENERGY_NOW;
    *p++ = POWER_SUPPLY_PROP_MODEL_NAME;
    *p++ = POWER_SUPPLY_PROP_MANUFACTURER;
    *p++ = POWER_SUPPLY_PROP_SERIAL_NUMBER;
    bat->bat_desc = (struct power_supply_desc) {
        .name = acpi_device_bid(adev),
        .type = POWER_SUPPLY_TYPE_BATTERY,
        .properties = bat->properties,
        .num_properties = p - bat->properties,
        .get_property = acpi_battery_get_property,
    };
    bat->alarm_supported = acpi_has_method(adev->handle, "_BTP");
    if (bat->alarm_supported) {
        if (!bat->alarm && capacity_valid(bat->design_capacity_warning))
            bat->alarm = bat->design_capacity_warning;
        acpi_execute_simple_method(adev->handle, "_BTP", bat->alarm);
    }
    struct power_supply_config cfg = {
        .drv_data = bat, .fwnode = acpi_fwnode_handle(adev),
        .attr_grp = bat->alarm_supported ? battery_groups : NULL,
    };
    struct power_supply *psy = power_supply_register_no_ws(&adev->dev, &bat->bat_desc, &cfg);
    if (IS_ERR(psy)) return PTR_ERR(psy);
    bat->bat = psy;
    return 0;
}

static void acpi_battery_unregister(struct acpi_battery *bat)
{
    if (bat->bat) power_supply_unregister(bat->bat);
    bat->bat = NULL;
}

/* Re-read static data on insertion and information changes. A change of the
 * reported capacity unit also changes the set of sysfs attributes. */
static int acpi_battery_update(struct acpi_battery *bat, bool info)
{
    mutex_lock(&bat->sysfs_lock);
    mutex_lock(&bat->lock);
    int rc = acpi_bus_get_status(bat->device);
    bat->state_valid = false;
    bool present = bat->device->status.battery_present;
    if (!rc && present && (!bat->bat || info)) {
        rc = acpi_battery_read_info(bat, true);
        if (rc) rc = acpi_battery_read_info(bat, false);
    }
    if (!rc && present) rc = acpi_battery_get_state(bat);
    mutex_unlock(&bat->lock);
    if (!rc) {
        if (!present || info) acpi_battery_unregister(bat);
        if (present && !bat->bat) rc = acpi_battery_register(bat);
        if (bat->bat) power_supply_changed(bat->bat);
    }
    mutex_unlock(&bat->sysfs_lock);
    return rc;
}

static int acpi_battery_add(struct acpi_device *adev)
{
    struct acpi_battery *bat = devm_kzalloc(&adev->dev, sizeof(*bat), GFP_KERNEL);
    if (!bat) return -ENOMEM;
    mutex_init(&bat->lock);
    mutex_init(&bat->sysfs_lock);
    bat->device = adev;
    strscpy(acpi_device_name(adev), "Battery");
    strscpy(acpi_device_class(adev), "battery");
    adev->driver_data = bat;
    int rc = acpi_battery_update(bat, true);
    if (rc) adev->driver_data = NULL;
    return rc;
}

static void acpi_battery_notify(struct acpi_device *adev, u32 event)
{
    acpi_battery_update(acpi_driver_data(adev), event == ACPI_BATTERY_NOTIFY_INFO);
}

static void acpi_battery_remove(struct acpi_device *adev)
{
    acpi_battery_unregister(acpi_driver_data(adev));
}

static const struct acpi_device_id battery_ids[] = { { .id = "PNP0C0A" }, {} };
MODULE_DEVICE_TABLE(acpi, battery_ids);
static struct acpi_driver acpi_battery_driver = {
    .name = "battery",
    .class = "battery",
    .ids = battery_ids,
    .flags = ACPI_DRIVER_ALL_NOTIFY_EVENTS,
    .ops = {
        .add = acpi_battery_add,
        .notify = acpi_battery_notify,
        .remove = acpi_battery_remove,
    },
};
module_acpi_driver(acpi_battery_driver);
