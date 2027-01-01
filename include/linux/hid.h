/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_HID_H
#define __LINUX_HID_H
#include <uapi/linux/hid.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/semaphore.h>
#include <linux/workqueue.h>

#define HID_MAX_USAGES 12288
#define HID_MAX_FIELDS 256
#define HID_MAX_IDS 256
#define HID_MIN_BUFFER_SIZE 64
#define HID_MAX_BUFFER_SIZE 16384
#define HID_MAIN_ITEM_CONSTANT 0x001
#define HID_MAIN_ITEM_VARIABLE 0x002
#define HID_MAIN_ITEM_RELATIVE 0x004
#define HID_MAIN_ITEM_WRAP 0x008
#define HID_MAIN_ITEM_NONLINEAR 0x010
#define HID_MAIN_ITEM_NO_PREFERRED 0x020
#define HID_MAIN_ITEM_NULL_STATE 0x040
#define HID_MAIN_ITEM_VOLATILE 0x080
#define HID_MAIN_ITEM_BUFFERED_BYTE 0x100
#define HID_COLLECTION_PHYSICAL 0
#define HID_COLLECTION_APPLICATION 1
#define HID_COLLECTION_LOGICAL 2
#define HID_COLLECTION_REPORT 3
#define HID_COLLECTION_NAMED_ARRAY 4
#define HID_COLLECTION_USAGE_SWITCH 5
#define HID_COLLECTION_USAGE_MODIFIER 6

#define HID_USAGE_PAGE 0xffff0000
#define HID_USAGE 0x0000ffff
#define HID_UP_UNDEFINED 0x00000000
#define HID_UP_GENDESK 0x00010000
#define HID_UP_SIMULATION 0x00020000
#define HID_UP_GENDEVCTRLS 0x00060000
#define HID_UP_KEYBOARD 0x00070000
#define HID_UP_LED 0x00080000
#define HID_UP_BUTTON 0x00090000
#define HID_UP_ORDINAL 0x000a0000
#define HID_UP_TELEPHONY 0x000b0000
#define HID_UP_CONSUMER 0x000c0000
#define HID_UP_DIGITIZER 0x000d0000
#define HID_UP_PID 0x000f0000
#define HID_UP_SENSOR 0x00200000
#define HID_UP_BATTERY 0x00850000
#define HID_UP_MSVENDOR 0xff000000
#define HID_GD_POINTER 0x00010001
#define HID_GD_MOUSE 0x00010002
#define HID_GD_JOYSTICK 0x00010004
#define HID_GD_GAMEPAD 0x00010005
#define HID_GD_KEYBOARD 0x00010006
#define HID_GD_KEYPAD 0x00010007
#define HID_GD_MULTIAXIS 0x00010008
#define HID_GD_X 0x00010030
#define HID_GD_Y 0x00010031
#define HID_GD_Z 0x00010032
#define HID_GD_RX 0x00010033
#define HID_GD_RY 0x00010034
#define HID_GD_RZ 0x00010035
#define HID_GD_SLIDER 0x00010036
#define HID_GD_DIAL 0x00010037
#define HID_GD_WHEEL 0x00010038
#define HID_GD_HATSWITCH 0x00010039
#define HID_GD_SYSTEM_CONTROL 0x00010080
#define HID_GD_RESOLUTION_MULTIPLIER 0x00010048
#define HID_CP_CONSUMER_CONTROL 0x000c0001
#define HID_CP_CONSUMERCONTROL 0x000c0001
#define HID_CP_AC_PAN 0x000c0238
#define HID_DG_DIGITIZER 0x000d0001
#define HID_DG_PEN 0x000d0002
#define HID_DG_LIGHTPEN 0x000d0003
#define HID_DG_TOUCHSCREEN 0x000d0004
#define HID_DG_TOUCHPAD 0x000d0005
#define HID_DG_STYLUS 0x000d0020
#define HID_DG_PUCK 0x000d0021
#define HID_DG_FINGER 0x000d0022
#define HID_DG_TIPPRESSURE 0x000d0030
#define HID_DG_INRANGE 0x000d0032
#define HID_DG_TOUCH 0x000d0033
#define HID_DG_INVERT 0x000d003c
#define HID_DG_TILT_X 0x000d003d
#define HID_DG_TILT_Y 0x000d003e
#define HID_DG_TIPSWITCH 0x000d0042
#define HID_DG_TIPSWITCH2 0x000d0043
#define HID_DG_BARRELSWITCH 0x000d0044
#define HID_DG_ERASER 0x000d0045
#define HID_DG_CONFIDENCE 0x000d0047
#define HID_DG_WIDTH 0x000d0048
#define HID_DG_HEIGHT 0x000d0049
#define HID_DG_CONTACTID 0x000d0051
#define HID_DG_INPUTMODE 0x000d0052
#define HID_DG_DEVICEINDEX 0x000d0053
#define HID_DG_CONTACTCOUNT 0x000d0054
#define HID_DG_CONTACTMAX 0x000d0055
#define HID_DG_SCANTIME 0x000d0056
#define HID_DG_BUTTONTYPE 0x000d0059

#define HID_CONNECT_HIDINPUT BIT(0)
#define HID_CONNECT_HIDINPUT_FORCE BIT(1)
#define HID_CONNECT_HIDRAW BIT(2)
#define HID_CONNECT_HIDDEV BIT(3)
#define HID_CONNECT_HIDDEV_FORCE BIT(4)
#define HID_CONNECT_FF BIT(5)
#define HID_CONNECT_DRIVER BIT(6)
#define HID_CONNECT_DEFAULT (HID_CONNECT_HIDINPUT | HID_CONNECT_HIDRAW | HID_CONNECT_HIDDEV | HID_CONNECT_FF)
#define HID_CLAIMED_INPUT BIT(0)
#define HID_CLAIMED_HIDDEV BIT(1)
#define HID_CLAIMED_HIDRAW BIT(2)
#define HID_CLAIMED_DRIVER BIT(3)
#define HID_GROUP_GENERIC 0x0001
#define HID_GROUP_MULTITOUCH 0x0002
#define HID_GROUP_SENSOR_HUB 0x0003
#define HID_GROUP_MULTITOUCH_WIN_8 0x0004
#define HID_QUIRK_NOGET BIT(3)
#define HID_QUIRK_MULTI_INPUT BIT(6)
#define HID_QUIRK_HIDINPUT_FORCE BIT(7)
#define HID_QUIRK_ALWAYS_POLL BIT(10)
#define HID_QUIRK_INPUT_PER_APP BIT(11)
#define HID_QUIRK_SKIP_OUTPUT_REPORTS BIT(16)
#define HID_QUIRK_SKIP_OUTPUT_REPORT_ID BIT(17)
#define HID_QUIRK_NO_OUTPUT_REPORTS_ON_INTR_EP BIT(18)
#define HID_QUIRK_HAVE_SPECIAL_DRIVER BIT(19)
#define HID_QUIRK_NO_INPUT_SYNC BIT(31)
#define HID_STAT_ADDED BIT(0)
#define HID_STAT_PARSED BIT(1)
#define HID_STAT_DUP_DETECTED BIT(2)
#define HID_STAT_REPROBED BIT(3)
#define HID_DEVICE(_bus, _group, _vendor, _product) \
    .bus = (_bus), .group = (_group), .vendor = (_vendor), .product = (_product)
#define HID_USB_DEVICE(v, p) HID_DEVICE(BUS_USB, HID_GROUP_ANY, v, p)
#define HID_BLUETOOTH_DEVICE(v, p) HID_DEVICE(BUS_BLUETOOTH, HID_GROUP_ANY, v, p)
#define HID_I2C_DEVICE(v, p) HID_DEVICE(BUS_I2C, HID_GROUP_ANY, v, p)

struct hid_class_descriptor {
    u8 bDescriptorType;
    __le16 wDescriptorLength;
} __attribute__((packed));
struct hid_descriptor {
    u8 bLength, bDescriptorType;
    __le16 bcdHID;
    u8 bCountryCode, bNumDescriptors;
    struct hid_class_descriptor desc[1];
} __attribute__((packed));
struct hid_device;
struct hid_input;
struct hid_driver;
struct hid_ll_driver;
struct hid_report;
struct hid_global {
    unsigned int usage_page;
    s32 logical_minimum, logical_maximum, physical_minimum, physical_maximum, unit_exponent;
    unsigned int unit, report_id, report_size, report_count;
};
#define HID_GLOBAL_STACK_SIZE 4
struct hid_local {
    unsigned int usage[HID_MAX_USAGES];
    u8 usage_size[HID_MAX_USAGES];
    unsigned int collection_index[HID_MAX_USAGES];
    unsigned int usage_index, usage_minimum, delimiter_depth, delimiter_branch;
};
struct hid_collection {
    int parent_idx;
    unsigned int type, usage, level;
};
struct hid_usage {
    unsigned int hid, collection_index, usage_index;
    s8 resolution_multiplier, wheel_factor;
    u16 code;
    u8 type;
    s16 hat_min, hat_max, hat_dir, wheel_accumulated;
};
struct hid_field {
    unsigned int physical, logical, application;
    struct hid_usage *usage;
    unsigned int maxusage, flags, report_offset, report_size, report_count, report_type;
    s32 *value, *new_value, *usages_priorities;
    s32 logical_minimum, logical_maximum, physical_minimum, physical_maximum, unit_exponent;
    unsigned int unit;
    bool ignored;
    struct hid_report *report;
    unsigned int index;
    struct hid_input *hidinput;
    u16 dpad;
    unsigned int slot_idx;
};
struct hid_field_entry {
    struct list_head list;
    struct hid_field *field;
    unsigned int index;
    s32 priority;
};
struct hid_report {
    struct list_head list, hidinput_list, field_entry_list;
    unsigned int id;
    enum hid_report_type type;
    unsigned int application;
    struct hid_field *field[HID_MAX_FIELDS];
    struct hid_field_entry *field_entries;
    unsigned int maxfield, size;
    struct hid_device *device;
    bool tool_active;
    unsigned int tool;
};
struct hid_report_enum {
    unsigned int numbered;
    struct list_head report_list;
    struct hid_report *report_id_hash[HID_MAX_IDS];
};
struct hid_input {
    struct list_head list;
    struct hid_report *report;
    struct input_dev *input;
    const char *name;
    struct list_head reports;
    unsigned int application;
    bool registered;
};

enum hid_type { HID_TYPE_OTHER, HID_TYPE_USBMOUSE, HID_TYPE_USBNONE };

struct hid_device {
    const u8 *dev_rdesc;
    unsigned int dev_rsize;
    const u8 *rdesc;
    unsigned int rsize;
    struct hid_collection *collection;
    unsigned int collection_size, maxcollection, maxapplication;
    u16 bus, group;
    u32 vendor, product, version;
    enum hid_type type;
    unsigned int country;
    struct hid_report_enum report_enum[HID_REPORT_TYPES];
    struct work_struct led_work;
    struct semaphore driver_input_lock;
    struct device dev;
    struct hid_driver *driver;
    void *devres_group_id;
    const struct hid_ll_driver *ll_driver;
    struct mutex ll_open_lock;
    unsigned int ll_open_count;
    unsigned long status;
    unsigned int claimed, quirks, initial_quirks;
    bool io_started;
    struct list_head inputs;
    void *hiddev, *hidraw;
    char name[128], phys[64], uniq[64];
    void *driver_data;
    int (*ff_init)(struct hid_device *);
};
#define HID_REPORT_ID(rep) .report_type = (rep)
#define HID_USAGE_ID(id, type, code) .usage_hid = (id), .usage_type = (type), .usage_code = (code)
#define HID_TERMINATOR (HID_ANY_ID - 1)
struct hid_report_id { unsigned int report_type; };
struct hid_usage_id { u32 usage_hid, usage_type, usage_code; };
struct hid_driver {
    char *name;
    const struct hid_device_id *id_table;
    struct list_head dyn_list;
    spinlock_t dyn_lock;
    bool (*match)(struct hid_device *, bool);
    int (*probe)(struct hid_device *, const struct hid_device_id *);
    void (*remove)(struct hid_device *);
    int (*reset_resume)(struct hid_device *);
    const struct hid_report_id *report_table;
    int (*raw_event)(struct hid_device *, struct hid_report *, u8 *, int);
    const struct hid_usage_id *usage_table;
    int (*event)(struct hid_device *, struct hid_field *, struct hid_usage *, s32);
    void (*report)(struct hid_device *, struct hid_report *);
    const u8 *(*report_fixup)(struct hid_device *, u8 *, unsigned int *);
    int (*input_mapping)(struct hid_device *, struct hid_input *, struct hid_field *,
                         struct hid_usage *, unsigned long **, int *);
    int (*input_mapped)(struct hid_device *, struct hid_input *, struct hid_field *,
                        struct hid_usage *, unsigned long **, int *);
    int (*input_configured)(struct hid_device *, struct hid_input *);
    void (*feature_mapping)(struct hid_device *, struct hid_field *, struct hid_usage *);
    struct device_driver driver;
};
struct hid_ll_driver {
    int (*start)(struct hid_device *);
    void (*stop)(struct hid_device *);
    int (*open)(struct hid_device *);
    void (*close)(struct hid_device *);
    int (*power)(struct hid_device *, int);
    int (*parse)(struct hid_device *);
    void (*request)(struct hid_device *, struct hid_report *, int);
    int (*wait)(struct hid_device *);
    int (*raw_request)(struct hid_device *, unsigned char, u8 *, size_t, unsigned char, int);
    int (*output_report)(struct hid_device *, u8 *, size_t);
    int (*idle)(struct hid_device *, int, int, int);
    bool (*may_wakeup)(struct hid_device *);
    unsigned int max_buffer_size;
};

#define to_hid_device(d) container_of(d, struct hid_device, dev)
#define to_hid_driver(d) container_of(d, struct hid_driver, driver)
#define hid_err(hdev, ...) dev_err(&(hdev)->dev, __VA_ARGS__)
#define hid_warn(hdev, ...) dev_warn(&(hdev)->dev, __VA_ARGS__)
#define hid_info(hdev, ...) dev_info(&(hdev)->dev, __VA_ARGS__)
#define hid_dbg(hdev, ...) dev_dbg(&(hdev)->dev, __VA_ARGS__)
static inline void *hid_get_drvdata(struct hid_device *hdev) { return dev_get_drvdata(&hdev->dev); }
static inline void hid_set_drvdata(struct hid_device *hdev, void *data) { dev_set_drvdata(&hdev->dev, data); }
static inline u32 hid_report_len(struct hid_report *report)
{
    return (report->size + 7) / 8 + !!report->id;
}
static inline bool hid_is_usb(const struct hid_device *hdev) { return hdev->bus == BUS_USB; }
extern const struct bus_type hid_bus_type;
/** Allocate a HID device. Pair with hid_destroy_device() even if registration fails. */
struct hid_device *hid_allocate_device(void);
int hid_add_device(struct hid_device *hdev);
void hid_destroy_device(struct hid_device *hdev);
const struct hid_device_id *hid_match_id(const struct hid_device *hdev, const struct hid_device_id *id);
bool hid_match_one_id(const struct hid_device *hdev, const struct hid_device_id *id);
int __hid_register_driver(struct hid_driver *driver, struct module *owner, const char *mod_name);
void hid_unregister_driver(struct hid_driver *driver);
#define hid_register_driver(drv) __hid_register_driver(drv, THIS_MODULE, KBUILD_MODNAME)
#define module_hid_driver(drv) module_driver(drv, hid_register_driver, hid_unregister_driver)

struct hid_report *hid_register_report(struct hid_device *hdev, enum hid_report_type type,
                                       unsigned int id, unsigned int application);
int hid_parse_report(struct hid_device *hdev, const u8 *start, unsigned int size);
int hid_open_report(struct hid_device *hdev);
static inline int hid_parse(struct hid_device *hdev) { return hid_open_report(hdev); }
struct hid_field *hid_find_field(struct hid_device *hdev, unsigned int type,
                                 unsigned int application, unsigned int usage);
struct hid_report *hid_validate_values(struct hid_device *hdev, enum hid_report_type type,
                                        unsigned int id, unsigned int index, unsigned int count);
int hid_set_field(struct hid_field *field, unsigned int offset, s32 value);
u8 *hid_alloc_report_buf(struct hid_report *report, gfp_t flags);
void hid_output_report(struct hid_report *report, u8 *data);
s32 hid_snto32(u32 value, unsigned int n);
u32 hid_field_extract(const struct hid_device *hdev, u8 *report, unsigned int offset, unsigned int n);
int hid_input_report(struct hid_device *hdev, enum hid_report_type type, u8 *data, u32 size,
                     int interrupt);
int hid_reset_resume(struct hid_device *hdev);
int hid_report_raw_event(struct hid_device *hdev, enum hid_report_type type, u8 *data, u32 size,
                         int interrupt);
int hid_connect(struct hid_device *hdev, unsigned int mask);
void hid_disconnect(struct hid_device *hdev);
static inline void hid_device_io_start(struct hid_device *hid)
{
    if (!hid->io_started) {
        hid->io_started = true;
        up(&hid->driver_input_lock);
    }
}
static inline void hid_device_io_stop(struct hid_device *hid)
{
    if (hid->io_started) {
        down(&hid->driver_input_lock);
        hid->io_started = false;
    }
}
static inline int hid_hw_power(struct hid_device *hid, int level)
{
    return hid->ll_driver->power ? hid->ll_driver->power(hid, level) : 0;
}
static inline int hid_hw_wait(struct hid_device *hid)
{
    return hid->ll_driver->wait ? hid->ll_driver->wait(hid) : 0;
}
int hid_hw_start(struct hid_device *hdev, unsigned int mask);
void hid_hw_stop(struct hid_device *hdev);
int hid_hw_open(struct hid_device *hdev);
void hid_hw_close(struct hid_device *hdev);
int hid_hw_raw_request(struct hid_device *hdev, unsigned char reportnum, u8 *buf, size_t len,
                        unsigned char rtype, enum hid_class_request reqtype);
int hid_hw_output_report(struct hid_device *hdev, u8 *buf, size_t len);
void hid_hw_request(struct hid_device *hdev, struct hid_report *report, enum hid_class_request reqtype);
int __hid_request(struct hid_device *hdev, struct hid_report *report, enum hid_class_request reqtype);
static inline void hid_map_usage(struct hid_input *hi, struct hid_usage *u,
                                 unsigned long **bits, int *max, u8 type, unsigned int code)
{
    struct input_dev *in = hi->input;
    switch (type) {
    case EV_KEY: *bits = in->keybit; *max = KEY_MAX; break;
    case EV_ABS: *bits = in->absbit; *max = ABS_MAX; break;
    case EV_REL: *bits = in->relbit; *max = REL_MAX; break;
    case EV_LED: *bits = in->ledbit; *max = LED_MAX; break;
    case EV_MSC: *bits = in->mscbit; *max = MSC_MAX; break;
    case EV_SW: *bits = in->swbit; *max = SW_MAX; break;
    default: return;
    }
    if (code <= (unsigned int)*max) {
        u->type = type;
        u->code = code;
    }
}
static inline void hid_map_usage_clear(struct hid_input *hi, struct hid_usage *u,
                                       unsigned long **bits, int *max, u8 type, unsigned int code)
{
    hid_map_usage(hi, u, bits, max, type, code);
    if (*bits && code <= (unsigned int)*max)
        clear_bit(code, *bits);
}
int hidinput_connect(struct hid_device *hdev, unsigned int force);
void hidinput_disconnect(struct hid_device *hdev);
void hidinput_hid_event(struct hid_device *hdev, struct hid_field *field,
                         struct hid_usage *usage, s32 value);
void hidinput_report_event(struct hid_device *hdev, struct hid_report *report);
s32 hidinput_calc_abs_res(const struct hid_field *field, u16 code);
#endif
