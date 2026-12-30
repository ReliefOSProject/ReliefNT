/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_INPUT_H
#define RELIEFNT_LINUX_INPUT_H
#include <uapi/linux/input.h>
#include <linux/device.h>
#include <linux/bitmap.h>
#include <linux/mutex.h>
#include <linux/timer.h>
#include <linux/ktime.h>
#include <linux/uuid.h>
#ifndef __KERNEL__
typedef unsigned long kernel_ulong_t;
#endif
#include <linux/mod_devicetable.h>

#define ABS_MT_FIRST ABS_MT_TOUCH_MAJOR
#define ABS_MT_LAST ABS_MT_TOOL_Y
struct input_mt;

struct input_value {
    unsigned short type, code;
    int value;
};

enum input_clock_type {
    INPUT_CLK_REAL, INPUT_CLK_MONO, INPUT_CLK_BOOT, INPUT_CLK_MAX,
};

struct input_handle;
struct file;
struct input_dev {
    const char *name, *phys, *uniq;
    struct input_id id;
    unsigned long propbit[BITS_TO_LONGS(INPUT_PROP_CNT)];
    unsigned long evbit[BITS_TO_LONGS(EV_CNT)];
    unsigned long keybit[BITS_TO_LONGS(KEY_CNT)];
    unsigned long relbit[BITS_TO_LONGS(REL_CNT)];
    unsigned long absbit[BITS_TO_LONGS(ABS_CNT)];
    unsigned long mscbit[BITS_TO_LONGS(MSC_CNT)];
    unsigned long ledbit[BITS_TO_LONGS(LED_CNT)];
    unsigned long sndbit[BITS_TO_LONGS(SND_CNT)];
    unsigned long ffbit[BITS_TO_LONGS(FF_CNT)];
    unsigned long swbit[BITS_TO_LONGS(SW_CNT)];
    unsigned int hint_events_per_packet;
    unsigned int keycodemax, keycodesize;
    void *keycode;
    int (*setkeycode)(struct input_dev *, const struct input_keymap_entry *, unsigned int *);
    int (*getkeycode)(struct input_dev *, struct input_keymap_entry *);
    struct ff_device *ff;
    struct input_dev_poller *poller;
    unsigned int repeat_key;
    struct timer_list timer;
    int rep[REP_CNT];
    struct input_mt *mt;
    struct input_absinfo *absinfo;
    unsigned long key[BITS_TO_LONGS(KEY_CNT)];
    unsigned long led[BITS_TO_LONGS(LED_CNT)];
    unsigned long snd[BITS_TO_LONGS(SND_CNT)];
    unsigned long sw[BITS_TO_LONGS(SW_CNT)];
    int (*open)(struct input_dev *);
    void (*close)(struct input_dev *);
    int (*flush)(struct input_dev *, struct file *);
    int (*event)(struct input_dev *, unsigned int, unsigned int, int);
    struct input_handle *grab;
    spinlock_t event_lock;
    struct mutex mutex;
    unsigned int users;
    bool going_away;
    struct device dev;
    struct list_head h_list, node;
    unsigned int num_vals, max_vals;
    struct input_value *vals;
    bool devres_managed;
    ktime_t timestamp[INPUT_CLK_MAX];
    bool inhibited;
};
#define to_input_dev(d) container_of(d, struct input_dev, dev)

struct input_handler {
    void *private;
    void (*event)(struct input_handle *, unsigned int, unsigned int, int);
    unsigned int (*events)(struct input_handle *, struct input_value *, unsigned int);
    bool (*filter)(struct input_handle *, unsigned int, unsigned int, int);
    bool (*match)(struct input_handler *, struct input_dev *);
    int (*connect)(struct input_handler *, struct input_dev *, const struct input_device_id *);
    void (*disconnect)(struct input_handle *);
    void (*start)(struct input_handle *);
    bool legacy_minors;
    int minor;
    const char *name;
    const struct input_device_id *id_table;
    struct list_head h_list, node;
};

struct input_handle {
    void *private;
    int open;
    const char *name;
    struct input_dev *dev;
    struct input_handler *handler;
    unsigned int (*handle_events)(struct input_handle *, struct input_value *, unsigned int);
    struct list_head d_node, h_node;
};

extern const struct class input_class;
struct input_dev *devm_input_allocate_device(struct device *parent);
bool input_device_enabled(struct input_dev *dev);
bool input_match_device_id(const struct input_dev *dev, const struct input_device_id *id);
int input_register_handler(struct input_handler *handler);
void input_unregister_handler(struct input_handler *handler);
int input_handler_for_each_handle(struct input_handler *handler, void *data,
                                  int (*fn)(struct input_handle *, void *));
int input_register_handle(struct input_handle *handle);
void input_unregister_handle(struct input_handle *handle);
int input_get_new_minor(int legacy_base, unsigned int legacy_num, bool allow_dynamic);
void input_free_minor(unsigned int minor);
int input_open_device(struct input_handle *handle);
void input_close_device(struct input_handle *handle);
int input_flush_device(struct input_handle *handle, struct file *file);
int input_grab_device(struct input_handle *handle);
void input_release_device(struct input_handle *handle);
void input_reset_device(struct input_dev *dev);
void input_set_timestamp(struct input_dev *dev, ktime_t timestamp);
ktime_t *input_get_timestamp(struct input_dev *dev);
void input_inject_event(struct input_handle *handle, unsigned int type, unsigned int code, int value);
void input_enable_softrepeat(struct input_dev *dev, int delay, int period);
void input_alloc_absinfo(struct input_dev *dev);
void input_copy_abs(struct input_dev *dst, unsigned int dst_axis,
                    const struct input_dev *src, unsigned int src_axis);
int input_scancode_to_scalar(const struct input_keymap_entry *ke, unsigned int *scancode);
int input_get_keycode(struct input_dev *dev, struct input_keymap_entry *ke);
int input_set_keycode(struct input_dev *dev, const struct input_keymap_entry *ke);
static inline struct input_dev *input_get_device(struct input_dev *dev)
{
    return dev && get_device(&dev->dev) ? dev : NULL;
}
static inline void input_put_device(struct input_dev *dev)
{
    if (dev) put_device(&dev->dev);
}
static inline void input_set_events_per_packet(struct input_dev *dev, int count)
{
    dev->hint_events_per_packet = count;
}

static inline void input_set_drvdata(struct input_dev *dev, void *data)
{
    dev_set_drvdata(&dev->dev, data);
}
static inline void *input_get_drvdata(struct input_dev *dev)
{
    return dev_get_drvdata(&dev->dev);
}
struct input_dev *input_allocate_device(void);
void input_free_device(struct input_dev *dev);
int input_register_device(struct input_dev *dev);
void input_unregister_device(struct input_dev *dev);
void input_set_capability(struct input_dev *dev, unsigned int type, unsigned int code);
void input_set_abs_params(struct input_dev *dev, unsigned int axis, int min, int max,
                          int fuzz, int flat);
static inline int input_abs_get_val(const struct input_dev *dev, unsigned int axis)
{
    return dev->absinfo[axis].value;
}
static inline void input_abs_set_val(struct input_dev *dev, unsigned int axis, int value)
{
    dev->absinfo[axis].value = value;
}
static inline void input_abs_set_res(struct input_dev *dev, unsigned int axis, int resolution)
{
    dev->absinfo[axis].resolution = resolution;
}
void input_event(struct input_dev *dev, unsigned int type, unsigned int code, int value);
static inline void input_report_key(struct input_dev *dev, unsigned int code, int value)
{
    input_event(dev, EV_KEY, code, !!value);
}
static inline void input_report_rel(struct input_dev *dev, unsigned int code, int value)
{
    input_event(dev, EV_REL, code, value);
}
static inline void input_report_abs(struct input_dev *dev, unsigned int code, int value)
{
    input_event(dev, EV_ABS, code, value);
}
static inline void input_sync(struct input_dev *dev)
{
    input_event(dev, EV_SYN, SYN_REPORT, 0);
}
static inline void input_report_switch(struct input_dev *dev, unsigned int code, int value)
{
    input_event(dev, EV_SW, code, !!value);
}
static inline void input_mt_sync(struct input_dev *dev)
{
    input_event(dev, EV_SYN, SYN_MT_REPORT, 0);
}
#endif
