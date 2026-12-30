/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/serio.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>
#include <linux/input.h>
#include <linux/sprintf.h>
#include <linux/array_size.h>
#include "atkbd-led.h"

struct atkbd {
    struct serio *serio;
    struct delayed_work leds;
    struct keyboard_led_command led;
    struct input_dev *dev;
    u16 keycode[256];
    char phys[48];
    u8 prefix, pause;
    bool stopping;
};

static void atkbd_leds(struct work_struct *work)
{
    struct atkbd *kbd = container_of(to_delayed_work(work), struct atkbd, leds);
    struct serio *port = kbd->serio;
    unsigned long flags;
    spin_lock_irqsave(&port->lock, flags);
    if (kbd->stopping) {
        spin_unlock_irqrestore(&port->lock, flags);
        return;
    }
    u8 byte, desired = test_bit(LED_SCROLLL, kbd->dev->led) |
                       (test_bit(LED_NUML, kbd->dev->led) << 1) |
                       (test_bit(LED_CAPSL, kbd->dev->led) << 2);
    if (keyboard_led_next(&kbd->led, desired, ktime_to_us(ktime_get()), 0, &byte) &&
        serio_write(port, byte))
        --kbd->led.phase;
    if (kbd->led.phase || kbd->led.applied != desired)
        schedule_delayed_work(&kbd->leds, msecs_to_jiffies(10));
    spin_unlock_irqrestore(&port->lock, flags);
}

static int atkbd_event(struct input_dev *dev, unsigned int type, unsigned int code, int value)
{
    struct atkbd *kbd = input_get_drvdata(dev);
    (void)code;
    (void)value;
    if (type != EV_LED) return -EINVAL;
    schedule_delayed_work(&kbd->leds, 0);
    return 0;
}

static irqreturn_t atkbd_interrupt(struct serio *port, u8 scancode, unsigned int flags)
{
    struct atkbd *kbd = serio_get_drvdata(port);
    struct input_dev *dev = kbd->dev;
    if (flags & (SERIO_PARITY | SERIO_TIMEOUT)) {
        kbd->prefix = kbd->pause = 0;
        return IRQ_HANDLED;
    }
    if (keyboard_led_reply(&kbd->led, scancode)) return IRQ_HANDLED;
    if (kbd->pause) {
        if (!--kbd->pause) {
            input_event(dev, EV_MSC, MSC_SCAN, 0xff);
            input_report_key(dev, KEY_PAUSE, 1);
            input_sync(dev);
            input_report_key(dev, KEY_PAUSE, 0);
            input_sync(dev);
        }
        return IRQ_HANDLED;
    }
    if (scancode == 0xe0 || scancode == 0xe1) {
        kbd->prefix = scancode == 0xe0 ? 0x80 : 0;
        if (scancode == 0xe1) kbd->pause = 5;
        return IRQ_HANDLED;
    }
    unsigned int scan = (scancode & 0x7f) | kbd->prefix;
    kbd->prefix = 0;
    unsigned int key = kbd->keycode[scan];
    if (!key) return IRQ_HANDLED;
    int value = (scancode & 0x80) ? 0 : test_bit(key, dev->key) ? 2 : 1;
    input_event(dev, EV_MSC, MSC_SCAN, scan);
    input_event(dev, EV_KEY, key, value);
    input_sync(dev);
    return IRQ_HANDLED;
}

static void atkbd_set_keycode_table(struct atkbd *kbd)
{
    /* Translated set 1. E0 extends the index into the upper half of the map. */
    static const u16 extended[128] = {
        [0x10] = KEY_PREVIOUSSONG, [0x19] = KEY_NEXTSONG, [0x1c] = KEY_KPENTER,
        [0x1d] = KEY_RIGHTCTRL, [0x20] = KEY_MUTE, [0x21] = KEY_CALC,
        [0x22] = KEY_PLAYPAUSE, [0x24] = KEY_STOPCD, [0x2e] = KEY_VOLUMEDOWN,
        [0x30] = KEY_VOLUMEUP, [0x32] = KEY_HOMEPAGE, [0x35] = KEY_KPSLASH,
        [0x37] = KEY_SYSRQ, [0x38] = KEY_RIGHTALT, [0x46] = KEY_PAUSE,
        [0x47] = KEY_HOME, [0x48] = KEY_UP, [0x49] = KEY_PAGEUP,
        [0x4b] = KEY_LEFT, [0x4d] = KEY_RIGHT, [0x4f] = KEY_END,
        [0x50] = KEY_DOWN, [0x51] = KEY_PAGEDOWN, [0x52] = KEY_INSERT,
        [0x53] = KEY_DELETE, [0x5b] = KEY_LEFTMETA, [0x5c] = KEY_RIGHTMETA,
        [0x5d] = KEY_COMPOSE, [0x5e] = KEY_POWER, [0x5f] = KEY_SLEEP,
        [0x63] = KEY_WAKEUP, [0x7f] = KEY_PAUSE,
    };
    for (unsigned int i = KEY_ESC; i <= KEY_KPDOT; ++i) kbd->keycode[i] = i;
    kbd->keycode[0x54] = KEY_SYSRQ;
    kbd->keycode[0x56] = KEY_102ND;
    kbd->keycode[0x57] = KEY_F11;
    kbd->keycode[0x58] = KEY_F12;
    memcpy(kbd->keycode + 128, extended, sizeof(extended));
    for (unsigned int i = 0; i < ARRAY_SIZE(kbd->keycode); ++i)
        if (kbd->keycode[i]) input_set_capability(kbd->dev, EV_KEY, kbd->keycode[i]);
}

static void atkbd_stop(struct atkbd *kbd)
{
    unsigned long flags;
    spin_lock_irqsave(&kbd->serio->lock, flags);
    kbd->stopping = true;
    spin_unlock_irqrestore(&kbd->serio->lock, flags);
    serio_close(kbd->serio);
    cancel_delayed_work_sync(&kbd->leds);
}

static int atkbd_connect(struct serio *port, struct serio_driver *drv)
{
    struct atkbd *kbd = devm_kzalloc(&port->dev, sizeof(*kbd), GFP_KERNEL);
    if (!kbd) return -ENOMEM;
    struct input_dev *dev = devm_input_allocate_device(&port->dev);
    if (!dev) return -ENOMEM;
    kbd->serio = port;
    kbd->dev = dev;
    kbd->led.applied = 0xff;
    INIT_DELAYED_WORK(&kbd->leds, atkbd_leds);
    serio_set_drvdata(port, kbd);
    input_set_drvdata(dev, kbd);
    snprintf(kbd->phys, sizeof(kbd->phys), "%s/input0", port->phys);
    dev->name = "AT Translated Set 2 keyboard";
    dev->phys = kbd->phys;
    dev->id = (struct input_id){BUS_I8042, 1, 1, 0xab83};
    dev->keycode = kbd->keycode;
    dev->keycodemax = ARRAY_SIZE(kbd->keycode);
    dev->keycodesize = sizeof(kbd->keycode[0]);
    dev->event = atkbd_event;
    atkbd_set_keycode_table(kbd);
    input_set_capability(dev, EV_MSC, MSC_SCAN);
    input_set_capability(dev, EV_LED, LED_NUML);
    input_set_capability(dev, EV_LED, LED_CAPSL);
    input_set_capability(dev, EV_LED, LED_SCROLLL);
    set_bit(EV_REP, dev->evbit);
    dev->rep[REP_DELAY] = 250;
    dev->rep[REP_PERIOD] = 33;
    int ret = serio_open(port, drv);
    if (ret) return ret;
    ret = input_register_device(dev);
    if (ret) atkbd_stop(kbd);
    else schedule_delayed_work(&kbd->leds, 1);
    return ret;
}

static void atkbd_disconnect(struct serio *port)
{
    struct atkbd *kbd = serio_get_drvdata(port);
    atkbd_stop(kbd);
    input_unregister_device(kbd->dev);
    serio_set_drvdata(port, NULL);
}

static const struct serio_device_id atkbd_ids[] = {
    { .type = SERIO_8042_XL, .proto = SERIO_ANY, .id = SERIO_ANY, .extra = SERIO_ANY },
    { }
};
MODULE_DEVICE_TABLE(serio, atkbd_ids);
static struct serio_driver atkbd_drv = {
    .driver = { .name = "atkbd" }, .id_table = atkbd_ids,
    .connect = atkbd_connect, .disconnect = atkbd_disconnect, .interrupt = atkbd_interrupt,
};
module_serio_driver(atkbd_drv);
