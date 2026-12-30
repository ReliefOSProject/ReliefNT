/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/power_supply.h>
#include <linux/compiler.h>
#include <linux/export.h>
#include <linux/kstrtox.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "power_supply.h"

struct power_supply_attr {
    struct device_attribute dev_attr;
    const char *key;
};

static ssize_t power_supply_show_property(struct device *, struct device_attribute *, char *);
static ssize_t power_supply_store_property(struct device *, struct device_attribute *, const char *, size_t);

#define PSY_ATTR(sym, filename) [POWER_SUPPLY_PROP_##sym] = { \
    .dev_attr = __ATTR(filename, 0444, power_supply_show_property, power_supply_store_property), \
    .key = "POWER_SUPPLY_" #sym }
static struct power_supply_attr power_supply_attrs[] = {
    PSY_ATTR(STATUS, status),
    PSY_ATTR(CHARGE_TYPE, charge_type),
    PSY_ATTR(HEALTH, health),
    PSY_ATTR(PRESENT, present),
    PSY_ATTR(ONLINE, online),
    PSY_ATTR(AUTHENTIC, authentic),
    PSY_ATTR(TECHNOLOGY, technology),
    PSY_ATTR(CYCLE_COUNT, cycle_count),
    PSY_ATTR(VOLTAGE_MAX, voltage_max),
    PSY_ATTR(VOLTAGE_MIN, voltage_min),
    PSY_ATTR(VOLTAGE_MAX_DESIGN, voltage_max_design),
    PSY_ATTR(VOLTAGE_MIN_DESIGN, voltage_min_design),
    PSY_ATTR(VOLTAGE_NOW, voltage_now),
    PSY_ATTR(VOLTAGE_AVG, voltage_avg),
    PSY_ATTR(VOLTAGE_OCV, voltage_ocv),
    PSY_ATTR(VOLTAGE_BOOT, voltage_boot),
    PSY_ATTR(CURRENT_MAX, current_max),
    PSY_ATTR(CURRENT_NOW, current_now),
    PSY_ATTR(CURRENT_AVG, current_avg),
    PSY_ATTR(CURRENT_BOOT, current_boot),
    PSY_ATTR(POWER_NOW, power_now),
    PSY_ATTR(POWER_AVG, power_avg),
    PSY_ATTR(CHARGE_FULL_DESIGN, charge_full_design),
    PSY_ATTR(CHARGE_EMPTY_DESIGN, charge_empty_design),
    PSY_ATTR(CHARGE_FULL, charge_full),
    PSY_ATTR(CHARGE_EMPTY, charge_empty),
    PSY_ATTR(CHARGE_NOW, charge_now),
    PSY_ATTR(CHARGE_AVG, charge_avg),
    PSY_ATTR(CHARGE_COUNTER, charge_counter),
    PSY_ATTR(CONSTANT_CHARGE_CURRENT, constant_charge_current),
    PSY_ATTR(CONSTANT_CHARGE_CURRENT_MAX, constant_charge_current_max),
    PSY_ATTR(CONSTANT_CHARGE_VOLTAGE, constant_charge_voltage),
    PSY_ATTR(CONSTANT_CHARGE_VOLTAGE_MAX, constant_charge_voltage_max),
    PSY_ATTR(CHARGE_CONTROL_LIMIT, charge_control_limit),
    PSY_ATTR(CHARGE_CONTROL_LIMIT_MAX, charge_control_limit_max),
    PSY_ATTR(CHARGE_CONTROL_START_THRESHOLD, charge_control_start_threshold),
    PSY_ATTR(CHARGE_CONTROL_END_THRESHOLD, charge_control_end_threshold),
    PSY_ATTR(CHARGE_BEHAVIOUR, charge_behaviour),
    PSY_ATTR(INPUT_CURRENT_LIMIT, input_current_limit),
    PSY_ATTR(INPUT_VOLTAGE_LIMIT, input_voltage_limit),
    PSY_ATTR(INPUT_POWER_LIMIT, input_power_limit),
    PSY_ATTR(ENERGY_FULL_DESIGN, energy_full_design),
    PSY_ATTR(ENERGY_EMPTY_DESIGN, energy_empty_design),
    PSY_ATTR(ENERGY_FULL, energy_full),
    PSY_ATTR(ENERGY_EMPTY, energy_empty),
    PSY_ATTR(ENERGY_NOW, energy_now),
    PSY_ATTR(ENERGY_AVG, energy_avg),
    PSY_ATTR(CAPACITY, capacity),
    PSY_ATTR(CAPACITY_ALERT_MIN, capacity_alert_min),
    PSY_ATTR(CAPACITY_ALERT_MAX, capacity_alert_max),
    PSY_ATTR(CAPACITY_ERROR_MARGIN, capacity_error_margin),
    PSY_ATTR(CAPACITY_LEVEL, capacity_level),
    PSY_ATTR(TEMP, temp),
    PSY_ATTR(TEMP_MAX, temp_max),
    PSY_ATTR(TEMP_MIN, temp_min),
    PSY_ATTR(TEMP_ALERT_MIN, temp_alert_min),
    PSY_ATTR(TEMP_ALERT_MAX, temp_alert_max),
    PSY_ATTR(TEMP_AMBIENT, temp_ambient),
    PSY_ATTR(TEMP_AMBIENT_ALERT_MIN, temp_ambient_alert_min),
    PSY_ATTR(TEMP_AMBIENT_ALERT_MAX, temp_ambient_alert_max),
    PSY_ATTR(TIME_TO_EMPTY_NOW, time_to_empty_now),
    PSY_ATTR(TIME_TO_EMPTY_AVG, time_to_empty_avg),
    PSY_ATTR(TIME_TO_FULL_NOW, time_to_full_now),
    PSY_ATTR(TIME_TO_FULL_AVG, time_to_full_avg),
    PSY_ATTR(TYPE, type),
    PSY_ATTR(USB_TYPE, usb_type),
    PSY_ATTR(SCOPE, scope),
    PSY_ATTR(PRECHARGE_CURRENT, precharge_current),
    PSY_ATTR(CHARGE_TERM_CURRENT, charge_term_current),
    PSY_ATTR(CALIBRATE, calibrate),
    PSY_ATTR(MANUFACTURE_YEAR, manufacture_year),
    PSY_ATTR(MANUFACTURE_MONTH, manufacture_month),
    PSY_ATTR(MANUFACTURE_DAY, manufacture_day),
    PSY_ATTR(MODEL_NAME, model_name),
    PSY_ATTR(MANUFACTURER, manufacturer),
    PSY_ATTR(SERIAL_NUMBER, serial_number),
};

#define PSY_ATTR_COUNT (POWER_SUPPLY_PROP_SERIAL_NUMBER + 1)
static struct attribute *attributes[PSY_ATTR_COUNT + 1];

static const char *const supply_types[] = {
    "Unknown", "Battery", "UPS", "Mains", "USB", "USB_DCP", "USB_CDP", "USB_ACA",
    "USB_C", "USB_PD", "USB_PD_DRP", "BrickID", "Wireless", NULL
};
static const char *const usb_types[] = {
    "Unknown", "SDP", "DCP", "CDP", "ACA", "C", "PD", "PD_DRP", "PD_PPS", "BrickID", NULL
};
static const char *const behaviours[] = { "auto", "inhibit-charge", "force-discharge", NULL };
static const char *const status[] = { "Unknown", "Charging", "Discharging", "Not charging", "Full", NULL };
static const char *const charge_types[] = {
    "Unknown", "N/A", "Trickle", "Fast", "Standard", "Adaptive", "Custom", "Long Life", "Bypass", NULL
};
static const char *const health[] = {
    "Unknown", "Good", "Overheat", "Dead", "Over voltage", "Unspecified failure", "Cold",
    "Watchdog timer expire", "Safety timer expire", "Over current", "Calibration required",
    "Warm", "Cool", "Hot", "No battery", NULL
};
static const char *const technologies[] = { "Unknown", "NiMH", "Li-ion", "Li-poly", "LiFe", "NiCd", "LiMn", NULL };
static const char *const levels[] = { "Unknown", "Critical", "Low", "Normal", "High", "Full", NULL };
static const char *const scopes[] = { "Unknown", "System", "Device", NULL };
static const char *const *const names[PSY_ATTR_COUNT] = {
    [POWER_SUPPLY_PROP_TYPE] = supply_types,
    [POWER_SUPPLY_PROP_STATUS] = status,
    [POWER_SUPPLY_PROP_CHARGE_TYPE] = charge_types,
    [POWER_SUPPLY_PROP_HEALTH] = health,
    [POWER_SUPPLY_PROP_TECHNOLOGY] = technologies,
    [POWER_SUPPLY_PROP_CAPACITY_LEVEL] = levels,
    [POWER_SUPPLY_PROP_SCOPE] = scopes,
    [POWER_SUPPLY_PROP_USB_TYPE] = usb_types,
    [POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR] = behaviours,
};

static int show_choices(char *buf, const char *const *choices, unsigned int available, int value)
{
    int len = 0;
    bool found = false;
    for (int i = 0; choices[i]; ++i) {
        if (!(available & (1U << i))) continue;
        if (i == value) found = true;
        len += sysfs_emit_at(buf, len, i == value ? "[%s] " : "%s ", choices[i]);
    }
    if (!found || !len) return -EINVAL;
    buf[len - 1] = '\n';
    return len;
}

int power_supply_charge_behaviour_parse(unsigned int available, const char *buf)
{
    for (int i = 0; behaviours[i]; ++i)
        if ((available & (1U << i)) && sysfs_streq(buf, behaviours[i])) return i;
    return -EINVAL;
}
EXPORT_SYMBOL_GPL(power_supply_charge_behaviour_parse);

ssize_t power_supply_charge_behaviour_show(struct device *dev, unsigned int available,
                                           enum power_supply_charge_behaviour behaviour, char *buf)
{
    (void)dev;
    return show_choices(buf, behaviours, available, behaviour);
}
EXPORT_SYMBOL_GPL(power_supply_charge_behaviour_show);

static enum power_supply_property attr_property(struct device_attribute *attr)
{
    return container_of(attr, struct power_supply_attr, dev_attr) - power_supply_attrs;
}

static ssize_t power_supply_show_property(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct power_supply *psy = dev_get_drvdata(dev);
    enum power_supply_property prop = attr_property(attr);
    union power_supply_propval val;
    if (prop == POWER_SUPPLY_PROP_TYPE) val.intval = psy->desc->type;
    else {
        int rc = power_supply_get_property(psy, prop, &val);
        if (rc) return rc;
    }
    if (prop >= POWER_SUPPLY_PROP_MODEL_NAME)
        return sysfs_emit(buf, "%s\n", val.strval);
    if (prop == POWER_SUPPLY_PROP_USB_TYPE)
        return show_choices(buf, usb_types, psy->desc->usb_types, val.intval);
    if (prop == POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR)
        return power_supply_charge_behaviour_show(dev, psy->desc->charge_behaviours, val.intval, buf);
    if (names[prop])
        for (int i = 0; names[prop][i]; ++i)
            if (val.intval == i) return sysfs_emit(buf, "%s\n", names[prop][i]);
    return sysfs_emit(buf, "%d\n", val.intval);
}

static ssize_t power_supply_store_property(struct device *dev, struct device_attribute *attr,
                                           const char *buf, size_t count)
{
    struct power_supply *psy = dev_get_drvdata(dev);
    enum power_supply_property prop = attr_property(attr);
    union power_supply_propval val;
    int rc = -EINVAL;
    if (names[prop]) {
        for (int i = 0; names[prop][i]; ++i) {
            if (!sysfs_streq(buf, names[prop][i])) continue;
            val.intval = i;
            rc = 0;
            break;
        }
    }
    if (rc) rc = kstrtoint(buf, 10, &val.intval);
    if (!rc) rc = power_supply_set_property(psy, prop, &val);
    return rc ? rc : (ssize_t)count;
}

static umode_t power_supply_attr_visible(struct kobject *obj, struct attribute *attr, int index)
{
    (void)index;
    struct power_supply *psy = dev_get_drvdata(kobj_to_dev(obj));
    enum power_supply_property prop = attr_property(container_of(attr, struct device_attribute, attr));
    if (prop == POWER_SUPPLY_PROP_TYPE) return 0444;
    if (!psy_has_property(psy->desc, prop)) return 0;
    return power_supply_property_is_writeable(psy, prop) > 0 ? 0644 : 0444;
}

static const struct attribute_group power_supply_attr_group = {
    .attrs = attributes, .is_visible = power_supply_attr_visible,
};
const struct attribute_group *power_supply_attr_groups[] = { &power_supply_attr_group, NULL };
void power_supply_init_attrs(void)
{
    for (int i = 0; i < PSY_ATTR_COUNT; ++i) attributes[i] = &power_supply_attrs[i].dev_attr.attr;
}

int power_supply_uevent(const struct device *dev, struct kobj_uevent_env *env)
{
    struct power_supply *psy = dev_get_drvdata(dev);
    int rc = add_uevent_var(env, "POWER_SUPPLY_NAME=%s", psy->desc->name);
    if (rc || READ_ONCE(psy->removing)) return rc;
    char *buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
    if (!buf) return -ENOMEM;
    for (size_t i = 0; i <= psy->desc->num_properties; ++i) {
        enum power_supply_property prop = i ? psy->desc->properties[i - 1] : POWER_SUPPLY_PROP_TYPE;
        if (i && prop == POWER_SUPPLY_PROP_TYPE) continue;
        struct power_supply_attr *attr = &power_supply_attrs[prop];
        ssize_t len = power_supply_show_property(&psy->dev, &attr->dev_attr, buf);
        if (len == -ENODEV || len == -ENODATA || len == -EAGAIN) continue;
        if (len < 0) { rc = len; break; }
        if (len && buf[len - 1] == '\n') buf[len - 1] = '\0';
        rc = add_uevent_var(env, "%s=%s", attr->key, buf);
        if (rc) break;
    }
    kfree(buf);
    return rc;
}
