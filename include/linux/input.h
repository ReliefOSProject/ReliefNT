/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_INPUT_H
#define RELIEFNT_LINUX_INPUT_H
#include <uapi/linux/input.h>
#include <linux/device.h>

#define ABS_MT_FIRST ABS_MT_TOUCH_MAJOR
#define ABS_MT_LAST ABS_MT_TOOL_Y
struct input_mt;

struct input_value {
    unsigned short type, code;
    int value;
};

#define INPUT_LONGS(n) (((n) + 8 * sizeof(long) - 1) / (8 * sizeof(long)))
struct input_dev {
    const char *name, *phys, *uniq;
    struct input_id id;
    unsigned long propbit[INPUT_LONGS(INPUT_PROP_CNT)];
    unsigned long evbit[INPUT_LONGS(EV_CNT)];
    unsigned long keybit[INPUT_LONGS(KEY_CNT)];
    unsigned long relbit[INPUT_LONGS(REL_CNT)];
    unsigned long absbit[INPUT_LONGS(ABS_CNT)];
    unsigned long ledbit[INPUT_LONGS(LED_CNT)];
    unsigned long key[INPUT_LONGS(KEY_CNT)];
    unsigned long led[INPUT_LONGS(LED_CNT)];
    struct input_absinfo *absinfo;
    struct input_mt *mt;
    struct device dev;
    /* IRQ-safe staging. Only completed packets become visible to evdev. */
    unsigned int num_vals, max_vals;
    struct input_value *vals;
    unsigned int native_kind;
};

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
static inline void input_mt_sync(struct input_dev *dev)
{
    input_event(dev, EV_SYN, SYN_MT_REPORT, 0);
}
#endif
