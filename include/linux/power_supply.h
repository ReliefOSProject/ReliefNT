/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_POWER_SUPPLY_H
#define _LINUX_POWER_SUPPLY_H
#include <linux/device.h>
#include <linux/workqueue.h>
#include <linux/notifier.h>

/* Quantities use microvolts, microamps, microwatts, microampere-hours and
 * microwatt-hours. Times are seconds and temperatures tenths of a degree C. */
enum {
    POWER_SUPPLY_STATUS_UNKNOWN,
    POWER_SUPPLY_STATUS_CHARGING,
    POWER_SUPPLY_STATUS_DISCHARGING,
    POWER_SUPPLY_STATUS_NOT_CHARGING,
    POWER_SUPPLY_STATUS_FULL,
};
enum {
    POWER_SUPPLY_CHARGE_TYPE_UNKNOWN,
    POWER_SUPPLY_CHARGE_TYPE_NONE,
    POWER_SUPPLY_CHARGE_TYPE_TRICKLE,
    POWER_SUPPLY_CHARGE_TYPE_FAST,
    POWER_SUPPLY_CHARGE_TYPE_STANDARD,
    POWER_SUPPLY_CHARGE_TYPE_ADAPTIVE,
    POWER_SUPPLY_CHARGE_TYPE_CUSTOM,
    POWER_SUPPLY_CHARGE_TYPE_LONGLIFE,
    POWER_SUPPLY_CHARGE_TYPE_BYPASS,
};
enum {
    POWER_SUPPLY_HEALTH_UNKNOWN,
    POWER_SUPPLY_HEALTH_GOOD,
    POWER_SUPPLY_HEALTH_OVERHEAT,
    POWER_SUPPLY_HEALTH_DEAD,
    POWER_SUPPLY_HEALTH_OVERVOLTAGE,
    POWER_SUPPLY_HEALTH_UNSPEC_FAILURE,
    POWER_SUPPLY_HEALTH_COLD,
    POWER_SUPPLY_HEALTH_WATCHDOG_TIMER_EXPIRE,
    POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE,
    POWER_SUPPLY_HEALTH_OVERCURRENT,
    POWER_SUPPLY_HEALTH_CALIBRATION_REQUIRED,
    POWER_SUPPLY_HEALTH_WARM,
    POWER_SUPPLY_HEALTH_COOL,
    POWER_SUPPLY_HEALTH_HOT,
    POWER_SUPPLY_HEALTH_NO_BATTERY,
};
enum {
    POWER_SUPPLY_TECHNOLOGY_UNKNOWN,
    POWER_SUPPLY_TECHNOLOGY_NiMH,
    POWER_SUPPLY_TECHNOLOGY_LION,
    POWER_SUPPLY_TECHNOLOGY_LIPO,
    POWER_SUPPLY_TECHNOLOGY_LiFe,
    POWER_SUPPLY_TECHNOLOGY_NiCd,
    POWER_SUPPLY_TECHNOLOGY_LiMn,
};
enum {
    POWER_SUPPLY_CAPACITY_LEVEL_UNKNOWN,
    POWER_SUPPLY_CAPACITY_LEVEL_CRITICAL,
    POWER_SUPPLY_CAPACITY_LEVEL_LOW,
    POWER_SUPPLY_CAPACITY_LEVEL_NORMAL,
    POWER_SUPPLY_CAPACITY_LEVEL_HIGH,
    POWER_SUPPLY_CAPACITY_LEVEL_FULL,
};
enum {
    POWER_SUPPLY_SCOPE_UNKNOWN,
    POWER_SUPPLY_SCOPE_SYSTEM,
    POWER_SUPPLY_SCOPE_DEVICE,
};
enum power_supply_property {
    POWER_SUPPLY_PROP_STATUS,
    POWER_SUPPLY_PROP_CHARGE_TYPE,
    POWER_SUPPLY_PROP_HEALTH,
    POWER_SUPPLY_PROP_PRESENT,
    POWER_SUPPLY_PROP_ONLINE,
    POWER_SUPPLY_PROP_AUTHENTIC,
    POWER_SUPPLY_PROP_TECHNOLOGY,
    POWER_SUPPLY_PROP_CYCLE_COUNT,
    POWER_SUPPLY_PROP_VOLTAGE_MAX,
    POWER_SUPPLY_PROP_VOLTAGE_MIN,
    POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN,
    POWER_SUPPLY_PROP_VOLTAGE_MIN_DESIGN,
    POWER_SUPPLY_PROP_VOLTAGE_NOW,
    POWER_SUPPLY_PROP_VOLTAGE_AVG,
    POWER_SUPPLY_PROP_VOLTAGE_OCV,
    POWER_SUPPLY_PROP_VOLTAGE_BOOT,
    POWER_SUPPLY_PROP_CURRENT_MAX,
    POWER_SUPPLY_PROP_CURRENT_NOW,
    POWER_SUPPLY_PROP_CURRENT_AVG,
    POWER_SUPPLY_PROP_CURRENT_BOOT,
    POWER_SUPPLY_PROP_POWER_NOW,
    POWER_SUPPLY_PROP_POWER_AVG,
    POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
    POWER_SUPPLY_PROP_CHARGE_EMPTY_DESIGN,
    POWER_SUPPLY_PROP_CHARGE_FULL,
    POWER_SUPPLY_PROP_CHARGE_EMPTY,
    POWER_SUPPLY_PROP_CHARGE_NOW,
    POWER_SUPPLY_PROP_CHARGE_AVG,
    POWER_SUPPLY_PROP_CHARGE_COUNTER,
    POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
    POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT_MAX,
    POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
    POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE_MAX,
    POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT,
    POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT_MAX,
    POWER_SUPPLY_PROP_CHARGE_CONTROL_START_THRESHOLD,
    POWER_SUPPLY_PROP_CHARGE_CONTROL_END_THRESHOLD,
    POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR,
    POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
    POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT,
    POWER_SUPPLY_PROP_INPUT_POWER_LIMIT,
    POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
    POWER_SUPPLY_PROP_ENERGY_EMPTY_DESIGN,
    POWER_SUPPLY_PROP_ENERGY_FULL,
    POWER_SUPPLY_PROP_ENERGY_EMPTY,
    POWER_SUPPLY_PROP_ENERGY_NOW,
    POWER_SUPPLY_PROP_ENERGY_AVG,
    POWER_SUPPLY_PROP_CAPACITY,
    POWER_SUPPLY_PROP_CAPACITY_ALERT_MIN,
    POWER_SUPPLY_PROP_CAPACITY_ALERT_MAX,
    POWER_SUPPLY_PROP_CAPACITY_ERROR_MARGIN,
    POWER_SUPPLY_PROP_CAPACITY_LEVEL,
    POWER_SUPPLY_PROP_TEMP,
    POWER_SUPPLY_PROP_TEMP_MAX,
    POWER_SUPPLY_PROP_TEMP_MIN,
    POWER_SUPPLY_PROP_TEMP_ALERT_MIN,
    POWER_SUPPLY_PROP_TEMP_ALERT_MAX,
    POWER_SUPPLY_PROP_TEMP_AMBIENT,
    POWER_SUPPLY_PROP_TEMP_AMBIENT_ALERT_MIN,
    POWER_SUPPLY_PROP_TEMP_AMBIENT_ALERT_MAX,
    POWER_SUPPLY_PROP_TIME_TO_EMPTY_NOW,
    POWER_SUPPLY_PROP_TIME_TO_EMPTY_AVG,
    POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
    POWER_SUPPLY_PROP_TIME_TO_FULL_AVG,
    POWER_SUPPLY_PROP_TYPE,
    POWER_SUPPLY_PROP_USB_TYPE,
    POWER_SUPPLY_PROP_SCOPE,
    POWER_SUPPLY_PROP_PRECHARGE_CURRENT,
    POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
    POWER_SUPPLY_PROP_CALIBRATE,
    POWER_SUPPLY_PROP_MANUFACTURE_YEAR,
    POWER_SUPPLY_PROP_MANUFACTURE_MONTH,
    POWER_SUPPLY_PROP_MANUFACTURE_DAY,
    POWER_SUPPLY_PROP_MODEL_NAME,
    POWER_SUPPLY_PROP_MANUFACTURER,
    POWER_SUPPLY_PROP_SERIAL_NUMBER,
};
enum power_supply_type {
    POWER_SUPPLY_TYPE_UNKNOWN,
    POWER_SUPPLY_TYPE_BATTERY,
    POWER_SUPPLY_TYPE_UPS,
    POWER_SUPPLY_TYPE_MAINS,
    POWER_SUPPLY_TYPE_USB,
    POWER_SUPPLY_TYPE_USB_DCP,
    POWER_SUPPLY_TYPE_USB_CDP,
    POWER_SUPPLY_TYPE_USB_ACA,
    POWER_SUPPLY_TYPE_USB_TYPE_C,
    POWER_SUPPLY_TYPE_USB_PD,
    POWER_SUPPLY_TYPE_USB_PD_DRP,
    POWER_SUPPLY_TYPE_APPLE_BRICK_ID,
    POWER_SUPPLY_TYPE_WIRELESS,
};
enum power_supply_usb_type {
    POWER_SUPPLY_USB_TYPE_UNKNOWN,
    POWER_SUPPLY_USB_TYPE_SDP,
    POWER_SUPPLY_USB_TYPE_DCP,
    POWER_SUPPLY_USB_TYPE_CDP,
    POWER_SUPPLY_USB_TYPE_ACA,
    POWER_SUPPLY_USB_TYPE_C,
    POWER_SUPPLY_USB_TYPE_PD,
    POWER_SUPPLY_USB_TYPE_PD_DRP,
    POWER_SUPPLY_USB_TYPE_PD_PPS,
    POWER_SUPPLY_USB_TYPE_APPLE_BRICK_ID,
};
enum power_supply_charge_behaviour {
    POWER_SUPPLY_CHARGE_BEHAVIOUR_AUTO,
    POWER_SUPPLY_CHARGE_BEHAVIOUR_INHIBIT_CHARGE,
    POWER_SUPPLY_CHARGE_BEHAVIOUR_FORCE_DISCHARGE,
};

enum power_supply_notifier_events { PSY_EVENT_PROP_CHANGED };
union power_supply_propval { int intval; const char *strval; };

struct power_supply;
struct power_supply_config {
    struct device_node *of_node;
    struct fwnode_handle *fwnode;
    void *drv_data;
    const struct attribute_group **attr_grp;
    char **supplied_to;
    size_t num_supplicants;
};

struct power_supply_desc {
    const char *name;
    enum power_supply_type type;
    u8 charge_behaviours;
    u32 usb_types;
    const enum power_supply_property *properties;
    size_t num_properties;
    int (*get_property)(struct power_supply *, enum power_supply_property, union power_supply_propval *);
    int (*set_property)(struct power_supply *, enum power_supply_property, const union power_supply_propval *);
    int (*property_is_writeable)(struct power_supply *, enum power_supply_property);
    void (*external_power_changed)(struct power_supply *);
    void (*set_charged)(struct power_supply *);
    bool no_thermal;
    int use_for_apm;
};

struct power_supply {
    const struct power_supply_desc *desc;
    char **supplied_to;
    size_t num_supplicants;
    char **supplied_from;
    size_t num_supplies;
    struct device_node *of_node;
    void *drv_data;
    struct device dev;
    struct work_struct changed_work;
    struct delayed_work deferred_register_work;
    spinlock_t changed_lock;
    bool changed, initialized, removing;
    atomic_t use_cnt;
    struct power_supply_battery_info *battery_info;
    struct thermal_zone_device *tzd;
};

#define to_power_supply(d) container_of(d, struct power_supply, dev)
struct power_supply *power_supply_register(struct device *parent, const struct power_supply_desc *desc,
                                           const struct power_supply_config *cfg);
struct power_supply *power_supply_register_no_ws(struct device *parent, const struct power_supply_desc *desc,
                                                 const struct power_supply_config *cfg);
struct power_supply *devm_power_supply_register(struct device *parent, const struct power_supply_desc *desc,
                                                const struct power_supply_config *cfg);
struct power_supply *devm_power_supply_register_no_ws(struct device *parent, const struct power_supply_desc *desc,
                                                      const struct power_supply_config *cfg);
int power_supply_charge_behaviour_parse(unsigned int available, const char *buf);
ssize_t power_supply_charge_behaviour_show(struct device *dev, unsigned int available,
                                           enum power_supply_charge_behaviour behaviour, char *buf);
void power_supply_unregister(struct power_supply *psy);
void *power_supply_get_drvdata(struct power_supply *psy);
struct power_supply *power_supply_get_by_name(const char *name);
void power_supply_put(struct power_supply *psy);
void power_supply_changed(struct power_supply *psy);
int power_supply_get_property(struct power_supply *psy, enum power_supply_property psp,
                              union power_supply_propval *val);
int power_supply_set_property(struct power_supply *psy, enum power_supply_property psp,
                              const union power_supply_propval *val);
int power_supply_property_is_writeable(struct power_supply *psy, enum power_supply_property psp);
int power_supply_get_property_from_supplier(struct power_supply *psy, enum power_supply_property psp,
                                            union power_supply_propval *val);
int power_supply_for_each_device(void *data, int (*fn)(struct device *, void *));
int power_supply_am_i_supplied(struct power_supply *psy);
int power_supply_is_system_supplied(void);
void power_supply_external_power_changed(struct power_supply *psy);
int power_supply_set_battery_charged(struct power_supply *psy);
int power_supply_reg_notifier(struct notifier_block *nb);
void power_supply_unreg_notifier(struct notifier_block *nb);
#endif
