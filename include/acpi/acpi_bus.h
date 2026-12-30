/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __ACPI_BUS_H__
#define __ACPI_BUS_H__
#include <acpi/acpi.h>
#include <linux/property.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>

struct acpi_device;
struct acpi_device_ops {
    int (*add)(struct acpi_device *);
    void (*remove)(struct acpi_device *);
    void (*notify)(struct acpi_device *, u32);
};
#define ACPI_DRIVER_ALL_NOTIFY_EVENTS 1
struct acpi_driver {
    char name[80], class[80];
    const struct acpi_device_id *ids;
    unsigned int flags;
    struct acpi_device_ops ops;
    struct device_driver drv;
};

enum {
    ACPI_BUS_TYPE_DEVICE, ACPI_BUS_TYPE_POWER, ACPI_BUS_TYPE_PROCESSOR,
    ACPI_BUS_TYPE_THERMAL, ACPI_BUS_TYPE_POWER_BUTTON, ACPI_BUS_TYPE_SLEEP_BUTTON,
};
struct acpi_device_status {
    u32 present:1, enabled:1, show_in_ui:1, functional:1, battery_present:1, reserved:27;
};
struct acpi_device_flags {
    u32 dynamic_status:1, removable:1, ejectable:1, power_manageable:1;
    u32 match_driver:1, initialized:1, visited:1, hotplug_notify:1;
    u32 is_dock_station:1, of_compatible_ok:1, coherent_dma:1, cca_seen:1;
};
struct acpi_hardware_id {
    struct list_head list;
    const char *id;
};
struct acpi_pnp_type {
    u32 hardware_id:1, bus_address:1, platform_id:1, backlight:1, reserved:28;
};
#define MAX_ACPI_DEVICE_NAME_LEN 40
#define MAX_ACPI_CLASS_NAME_LEN 20
typedef char acpi_bus_id[8];
typedef u64 acpi_bus_address;
typedef char acpi_device_name[MAX_ACPI_DEVICE_NAME_LEN];
typedef char acpi_device_class[MAX_ACPI_CLASS_NAME_LEN];
struct acpi_device_pnp {
    acpi_bus_id bus_id;
    int instance_no;
    struct acpi_pnp_type type;
    acpi_bus_address bus_address;
    char *unique_id;
    struct list_head ids;
    acpi_device_name device_name;
    acpi_device_class device_class;
};

struct acpi_device_physical_node {
    struct list_head node;
    struct device *dev;
    unsigned int node_id;
    bool put_online:1;
};
struct acpi_device_data {
    const void *pointer;
    struct list_head properties, subnodes;
};
struct acpi_device_power_flags {
    u32 explicit_get:1, power_resources:1, inrush_current:1, power_removed:1;
    u32 ignore_parent:1, dsw_present:1, reserved:26;
};
struct acpi_device_power_state {
    struct list_head resources;
    struct { u8 valid:1, explicit_set:1, reserved:6; } flags;
    int power, latency;
};
struct acpi_device_power {
    int state;
    struct acpi_device_power_flags flags;
    struct acpi_device_power_state states[ACPI_D_STATE_COUNT];
    u8 state_for_enumeration;
};
struct acpi_device {
    u32 pld_crc;
    int device_type;
    acpi_handle handle;
    struct fwnode_handle fwnode;
    struct list_head wakeup_list, del_list;
    struct acpi_device_status status;
    struct acpi_device_flags flags;
    struct acpi_device_pnp pnp;
    struct acpi_device_power power;
    struct acpi_device_data data;
    void *driver_data;
    struct device dev;
    unsigned int physical_node_count, dep_unmet;
    struct list_head physical_node_list;
    struct mutex physical_node_lock;
    void (*remove)(struct acpi_device *);
};
extern const struct bus_type acpi_bus_type;
extern const struct fwnode_operations acpi_device_fwnode_ops;
#define to_acpi_device(d) container_of(d, struct acpi_device, dev)
#define to_acpi_driver(d) container_of(d, struct acpi_driver, drv)
#define acpi_device_bid(d) ((d)->pnp.bus_id)
#define acpi_device_adr(d) ((d)->pnp.bus_address)
#define acpi_device_uid(d) ((d)->pnp.unique_id)
#define acpi_device_name(d) ((d)->pnp.device_name)
#define acpi_device_class(d) ((d)->pnp.device_class)
#define acpi_dev_name(d) dev_name(&(d)->dev)
#define acpi_device_handle(d) ((d)->handle)
static inline struct fwnode_handle *acpi_fwnode_handle(struct acpi_device *adev)
{
    return adev ? &adev->fwnode : NULL;
}
int acpi_bind_one(struct device *dev, struct acpi_device *adev);
int acpi_unbind_one(struct device *dev);
int acpi_bus_get_private_data(acpi_handle handle, void **data);
int acpi_bus_attach_private_data(acpi_handle handle, void *data);
void acpi_bus_detach_private_data(acpi_handle handle);
struct device *acpi_get_first_physical_node(struct acpi_device *adev);
static inline void *acpi_driver_data(struct acpi_device *d) { return d->driver_data; }
static inline struct acpi_device *acpi_dev_parent(struct acpi_device *d)
{
    return d->dev.parent ? to_acpi_device(d->dev.parent) : NULL;
}
static inline struct acpi_device *acpi_dev_get(struct acpi_device *d)
{
    if (d) get_device(&d->dev);
    return d;
}
static inline void acpi_dev_put(struct acpi_device *d)
{
    if (d) put_device(&d->dev);
}
static inline bool acpi_device_enumerated(struct acpi_device *d)
{
    return d && d->flags.initialized && d->flags.visited;
}
static inline bool acpi_device_is_present(const struct acpi_device *d)
{
    return d && (d->status.present || d->status.functional);
}

void acpi_set_modalias(struct acpi_device *adev, const char *default_id, char *modalias, size_t len);
/// Parse the integer form of an ACPI device's unique ID.
int acpi_dev_uid_to_integer(struct acpi_device *adev, u64 *integer);
const char *acpi_device_hid(struct acpi_device *d);
bool is_acpi_device_node(const struct fwnode_handle *node);
struct acpi_device *to_acpi_device_node(const struct fwnode_handle *node);
struct acpi_device *acpi_fetch_acpi_dev(acpi_handle handle);
struct acpi_device *acpi_get_acpi_dev(acpi_handle handle);
struct acpi_device *acpi_dev_get_first_match_dev(const char *hid, const char *uid, s64 hrv);
struct acpi_device *acpi_dev_get_next_match_dev(struct acpi_device *d, const char *hid,
                                               const char *uid, s64 hrv);
struct acpi_device *acpi_find_child_device(struct acpi_device *parent, u64 address, bool check_children);
/** Evaluate _DSM. A successful result belongs to the caller and is released with ACPI_FREE(). */
union acpi_object *acpi_evaluate_dsm(acpi_handle handle, const guid_t *guid,
                                      u64 rev, u64 func, union acpi_object *argv4);
union acpi_object *acpi_evaluate_dsm_typed(acpi_handle handle, const guid_t *guid,
                                            u64 rev, u64 func, union acpi_object *argv4,
                                            acpi_object_type type);
bool acpi_check_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 funcs);
static inline bool acpi_device_power_manageable(struct acpi_device *adev)
{
    return adev->flags.power_manageable;
}
bool acpi_bus_power_manageable(acpi_handle handle);
int acpi_device_get_power(struct acpi_device *device, int *state);
int acpi_dev_pm_attach(struct device *dev, bool power_on);
void acpi_dev_pm_detach(struct device *dev, bool power_off);
int acpi_subsys_runtime_suspend(struct device *dev);
int acpi_subsys_runtime_resume(struct device *dev);
int acpi_device_set_power(struct acpi_device *device, int state);
int acpi_device_update_power(struct acpi_device *device, int *state_p);
int acpi_device_fix_up_power(struct acpi_device *device);
int acpi_bus_set_power(acpi_handle handle, int state);
int acpi_bus_get_status(struct acpi_device *d);
bool acpi_has_method(acpi_handle handle, char *name);
acpi_status acpi_execute_simple_method(acpi_handle handle, char *name, u64 arg);
acpi_status acpi_evaluate_integer(acpi_handle handle, acpi_string path,
                                  struct acpi_object_list *args, unsigned long long *value);
int acpi_dev_install_notify_handler(struct acpi_device *adev, u32 type,
                                    acpi_notify_handler handler, void *ctx);
void acpi_dev_remove_notify_handler(struct acpi_device *adev, u32 type, acpi_notify_handler handler);
int acpi_match_device_ids(struct acpi_device *d, const struct acpi_device_id *ids);
const struct acpi_device_id *acpi_match_device(const struct acpi_device_id *ids, const struct device *dev);
const void *acpi_device_get_match_data(const struct device *dev);
int __acpi_bus_register_driver(struct acpi_driver *driver, struct module *owner);
void acpi_bus_unregister_driver(struct acpi_driver *driver);
#define acpi_bus_register_driver(drv) __acpi_bus_register_driver(drv, THIS_MODULE)
#define module_acpi_driver(drv) module_driver(drv, acpi_bus_register_driver, acpi_bus_unregister_driver)
#endif
