/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/hid.h>
#include <linux/array_size.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/bitmap.h>

/* HID Usage Tables, Keyboard/Keypad page (0x07). */
static const unsigned short hid_keyboard[256] = {
    [0x04] = KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H,
             KEY_I, KEY_J, KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P,
             KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
    [0x1e] = KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
    [0x28] = KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS,
             KEY_EQUAL, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_BACKSLASH,
             KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE, KEY_COMMA, KEY_DOT, KEY_SLASH,
             KEY_CAPSLOCK,
    [0x3a] = KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
             KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    [0x46] = KEY_SYSRQ, KEY_SCROLLLOCK, KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP,
             KEY_DELETE, KEY_END, KEY_PAGEDOWN, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
    [0x53] = KEY_NUMLOCK, KEY_KPSLASH, KEY_KPASTERISK, KEY_KPMINUS, KEY_KPPLUS,
             KEY_KPENTER, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6,
             KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT, KEY_102ND, KEY_COMPOSE,
             KEY_POWER, KEY_KPEQUAL,
    [0x68] = KEY_F13, KEY_F14, KEY_F15, KEY_F16, KEY_F17, KEY_F18,
             KEY_F19, KEY_F20, KEY_F21, KEY_F22, KEY_F23, KEY_F24,
    [0x74] = KEY_OPEN, KEY_HELP, KEY_PROPS, KEY_FRONT, KEY_STOP, KEY_AGAIN,
             KEY_UNDO, KEY_CUT, KEY_COPY, KEY_PASTE, KEY_FIND, KEY_MUTE,
             KEY_VOLUMEUP, KEY_VOLUMEDOWN,
    [0x85] = KEY_KPCOMMA,
    [0x87] = KEY_RO, KEY_KATAKANAHIRAGANA, KEY_YEN, KEY_HENKAN, KEY_MUHENKAN,
             KEY_KPJPCOMMA,
    [0x90] = KEY_HANGEUL, KEY_HANJA, KEY_KATAKANA, KEY_HIRAGANA, KEY_ZENKAKUHANKAKU,
    [0xe0] = KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA,
             KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA,
};


static unsigned int consumer_key(unsigned int usage)
{
    switch (usage) {
    case 0x30: return KEY_POWER;
    case 0x32: return KEY_SLEEP;
    case 0x40: return KEY_MENU;
    case 0x6f: return KEY_BRIGHTNESSUP;
    case 0x70: return KEY_BRIGHTNESSDOWN;
    case 0xb0: return KEY_PLAY;
    case 0xb1: return KEY_PAUSE;
    case 0xb2: return KEY_RECORD;
    case 0xb3: return KEY_FASTFORWARD;
    case 0xb4: return KEY_REWIND;
    case 0xb5: return KEY_NEXTSONG;
    case 0xb6: return KEY_PREVIOUSSONG;
    case 0xb7: return KEY_STOPCD;
    case 0xb8: return KEY_EJECTCD;
    case 0xcd: return KEY_PLAYPAUSE;
    case 0xe2: return KEY_MUTE;
    case 0xe9: return KEY_VOLUMEUP;
    case 0xea: return KEY_VOLUMEDOWN;
    case 0x18a: return KEY_MAIL;
    case 0x192: return KEY_CALC;
    case 0x194: return KEY_FILE;
    case 0x196: return KEY_WWW;
    case 0x221: return KEY_SEARCH;
    case 0x223: return KEY_HOMEPAGE;
    case 0x224: return KEY_BACK;
    case 0x225: return KEY_FORWARD;
    case 0x226: return KEY_STOP;
    case 0x227: return KEY_REFRESH;
    case 0x22a: return KEY_BOOKMARKS;
    default: return 0;
    }
}

s32 hidinput_calc_abs_res(const struct hid_field *field, u16 code)
{
    s64 logical = (s64)field->logical_maximum - field->logical_minimum;
    s64 physical = (s64)field->physical_maximum - field->physical_minimum;
    int exp = field->unit_exponent;
    if (logical <= 0 || physical <= 0 || exp > 16 || exp < -16)
        return 0;
    switch (code) {
    case ABS_X: case ABS_Y: case ABS_Z: case ABS_MT_POSITION_X: case ABS_MT_POSITION_Y:
    case ABS_MT_TOOL_X: case ABS_MT_TOOL_Y: case ABS_MT_TOUCH_MAJOR: case ABS_MT_TOUCH_MINOR:
        if (field->unit == 0x11)
            exp++;
        else if (field->unit == 0x13) {
            physical *= 254;
            exp--;
        } else {
            return 0;
        }
        break;
    case ABS_RX: case ABS_RY: case ABS_RZ: case ABS_TILT_X: case ABS_TILT_Y:
        if (field->unit == 0x14) {
            logical *= 573;
            exp++;
        } else if (field->unit != 0x12) {
            return 0;
        }
        break;
    default:
        return 0;
    }
    while (exp < 0) {
        if (logical > INT64_MAX / 10)
            return 0;
        logical *= 10;
        exp++;
    }
    while (exp > 0) {
        if (physical > INT64_MAX / 10)
            return 0;
        physical *= 10;
        exp--;
    }
    s64 result = logical / physical + (logical % physical >= (physical + 1) / 2);
    return result <= INT32_MAX ? result : 0;
}
EXPORT_SYMBOL_GPL(hidinput_calc_abs_res);

static void hidinput_map(struct hid_input *hi, struct hid_field *f, struct hid_usage *u,
                         unsigned long **bits, int *max)
{
    unsigned int id = u->hid & HID_USAGE;
    unsigned int type = EV_KEY, code = 0;
    bool relative = f->flags & HID_MAIN_ITEM_RELATIVE;
    switch (u->hid & HID_USAGE_PAGE) {
    case HID_UP_KEYBOARD:
        if (id < ARRAY_SIZE(hid_keyboard))
            code = hid_keyboard[id];
        if (code)
            set_bit(EV_REP, hi->input->evbit);
        break;
    case HID_UP_BUTTON:
        if (!id)
            return;
        if (f->application == HID_GD_GAMEPAD)
            code = BTN_GAMEPAD + id - 1;
        else if (f->application == HID_GD_JOYSTICK)
            code = BTN_JOYSTICK + id - 1;
        else
            code = BTN_MOUSE + id - 1;
        break;
    case HID_UP_LED:
        if (id < 1 || id > 5)
            return;
        type = EV_LED;
        code = id - 1;
        break;
    case HID_UP_GENDESK:
        if (u->hid >= HID_GD_X && u->hid <= HID_GD_RZ) {
            type = relative ? EV_REL : EV_ABS;
            code = id - 0x30;
        } else if (u->hid == HID_GD_WHEEL || u->hid == HID_GD_DIAL || u->hid == HID_GD_SLIDER) {
            type = relative ? EV_REL : EV_ABS;
            code = u->hid == HID_GD_WHEEL ? (relative ? REL_WHEEL : ABS_WHEEL) :
                   u->hid == HID_GD_DIAL ? (relative ? REL_DIAL : ABS_RUDDER) :
                                          (relative ? REL_MISC : ABS_THROTTLE);
        } else if (u->hid == HID_GD_HATSWITCH) {
            u->hat_min = f->logical_minimum;
            u->hat_max = f->logical_maximum;
            input_set_abs_params(hi->input, ABS_HAT0Y, -1, 1, 0, 0);
            code = ABS_HAT0X;
            type = EV_ABS;
        } else if (id >= 0x81 && id <= 0x83) {
            code = id == 0x81 ? KEY_POWER : id == 0x82 ? KEY_SLEEP : KEY_WAKEUP;
        }
        break;
    case HID_UP_CONSUMER:
        if (u->hid == HID_CP_AC_PAN) {
            type = EV_REL;
            code = REL_HWHEEL;
        } else {
            code = consumer_key(id);
        }
        break;
    case HID_UP_DIGITIZER:
        switch (u->hid) {
        case HID_DG_TIPSWITCH: case HID_DG_TOUCH: code = BTN_TOUCH; break;
        case HID_DG_BARRELSWITCH: code = BTN_STYLUS; break;
        case HID_DG_INVERT: case HID_DG_ERASER: code = BTN_TOOL_RUBBER; break;
        case HID_DG_INRANGE: code = f->physical == HID_DG_FINGER ? BTN_TOOL_FINGER : BTN_TOOL_PEN; break;
        case HID_DG_TIPPRESSURE: type = EV_ABS; code = ABS_PRESSURE; break;
        case HID_DG_TILT_X: type = EV_ABS; code = ABS_TILT_X; break;
        case HID_DG_TILT_Y: type = EV_ABS; code = ABS_TILT_Y; break;
        }
        break;
    }
    if (type != EV_KEY || code)
        hid_map_usage(hi, u, bits, max, type, code);
}

static void hidinput_configure_usage(struct hid_device *hid, struct hid_input *hi,
                                     struct hid_field *f, struct hid_usage *u)
{
    struct input_dev *input = hi->input;
    unsigned long *bits = NULL;
    int max = 0, ret = 0;
    if (f->flags & HID_MAIN_ITEM_CONSTANT)
        return;
    if (hid->driver->input_mapping)
        ret = hid->driver->input_mapping(hid, hi, f, u, &bits, &max);
    if (ret < 0)
        return;
    if (!ret)
        hidinput_map(hi, f, u, &bits, &max);
    if (!u->type || !bits || u->code > max)
        return;
    if (hid->driver->input_mapped && hid->driver->input_mapped(hid, hi, f, u, &bits, &max) < 0)
        return;
    input_set_capability(input, u->type, u->code);
    if (u->type == EV_ABS && input->absinfo) {
        bool hat = u->hid == HID_GD_HATSWITCH;
        input_set_abs_params(input, u->code, hat ? -1 : f->logical_minimum,
                             hat ? 1 : f->logical_maximum, 0, 0);
        input_abs_set_res(input, u->code, hidinput_calc_abs_res(f, u->code));
    } else if (u->type == EV_KEY) {
        input_set_capability(input, EV_MSC, MSC_SCAN);
    } else if (u->type == EV_REL && (u->code == REL_WHEEL || u->code == REL_HWHEEL)) {
        input_set_capability(input, EV_REL,
                             u->code == REL_WHEEL ? REL_WHEEL_HI_RES : REL_HWHEEL_HI_RES);
    }
}

static int hidinput_open(struct input_dev *input)
{
    return hid_hw_open(input_get_drvdata(input));
}

static void hidinput_close(struct input_dev *input)
{
    hid_hw_close(input_get_drvdata(input));
}

static void hidinput_led_worker(struct work_struct *work)
{
    struct hid_device *hid = container_of(work, struct hid_device, led_work);
    struct hid_report *r;
    list_for_each_entry(r, &hid->report_enum[HID_OUTPUT_REPORT].report_list, list) {
        bool led = false;
        for (unsigned int i = 0; i < r->maxfield; i++) {
            struct hid_field *f = r->field[i];
            if (!f->hidinput)
                continue;
            for (unsigned int j = 0; j < f->report_count; j++) {
                if (f->usage[j].type != EV_LED)
                    continue;
                led = true;
                f->value[j] = test_bit(f->usage[j].code, f->hidinput->input->led);
            }
        }
        if (led)
            hid_hw_request(hid, r, HID_REQ_SET_REPORT);
    }
}

static int hidinput_input_event(struct input_dev *input, unsigned int type, unsigned int code, int value)
{
    (void)code;
    (void)value;
    if (type != EV_LED)
        return -EINVAL;
    struct hid_device *hid = input_get_drvdata(input);
    queue_work(system_unbound_wq, &hid->led_work);
    return 0;
}

static struct hid_input *hidinput_allocate(struct hid_device *hid, struct hid_report *r)
{
    struct hid_input *hi;
    list_for_each_entry(hi, &hid->inputs, list) {
        if (hid->quirks & HID_QUIRK_MULTI_INPUT) {
            if (hi->report == r)
                return hi;
        } else if (!(hid->quirks & HID_QUIRK_INPUT_PER_APP) || hi->application == r->application) {
            return hi;
        }
    }
    hi = kzalloc(sizeof(*hi), GFP_KERNEL);
    if (!hi)
        return NULL;
    struct input_dev *input = input_allocate_device();
    if (!input) {
        kfree(hi);
        return NULL;
    }
    hi->input = input;
    hi->application = r->application;
    hi->report = r;
    hi->name = hid->name;
    INIT_LIST_HEAD(&hi->reports);
    list_add_tail(&hi->list, &hid->inputs);
    input->name = hi->name;
    input->phys = hid->phys;
    input->uniq = hid->uniq;
    input->dev.parent = &hid->dev;
    input->id = (struct input_id){ hid->bus, hid->vendor, hid->product, hid->version };
    input->open = hidinput_open;
    input->close = hidinput_close;
    input->event = hidinput_input_event;
    input_set_drvdata(input, hid);
    return hi;
}

int hidinput_connect(struct hid_device *hid, unsigned int force)
{
    struct hid_report *r;
    struct hid_input *hi;
    unsigned int added = 0;
    int ret = -ENOMEM;
    INIT_WORK(&hid->led_work, hidinput_led_worker);
    if (hid->driver->feature_mapping)
        list_for_each_entry(r, &hid->report_enum[HID_FEATURE_REPORT].report_list, list)
            for (unsigned int i = 0; i < r->maxfield; i++) {
                struct hid_field *f = r->field[i];
                for (unsigned int j = 0; j < f->maxusage; j++)
                    hid->driver->feature_mapping(hid, f, &f->usage[j]);
            }
    for (int type = HID_INPUT_REPORT; type <= HID_OUTPUT_REPORT; type++) {
        if (type == HID_OUTPUT_REPORT && (hid->quirks & HID_QUIRK_SKIP_OUTPUT_REPORTS))
            break;
        list_for_each_entry(r, &hid->report_enum[type].report_list, list) {
            if (!r->maxfield)
                continue;
            hi = hidinput_allocate(hid, r);
            if (!hi)
                goto fail;
            list_add_tail(&r->hidinput_list, &hi->reports);
            for (unsigned int i = 0; i < r->maxfield; i++) {
                struct hid_field *f = r->field[i];
                f->hidinput = hi;
                for (unsigned int j = 0; j < f->maxusage; j++)
                    hidinput_configure_usage(hid, hi, f, &f->usage[j]);
            }
        }
    }
    list_for_each_entry(hi, &hid->inputs, list) {
        if (hid->driver->input_configured) {
            ret = hid->driver->input_configured(hid, hi);
            if (ret)
                goto fail;
        }
        if (!force && bitmap_empty(hi->input->evbit, EV_CNT))
            continue;
        ret = input_register_device(hi->input);
        if (ret)
            goto fail;
        hi->registered = true;
        added++;
    }
    if (added)
        return 0;
    ret = -ENODEV;
fail:
    hidinput_disconnect(hid);
    return ret;
}
EXPORT_SYMBOL_GPL(hidinput_connect);

void hidinput_disconnect(struct hid_device *hid)
{
    struct hid_input *hi, *tmp;
    struct hid_report *r;
    list_for_each_entry(hi, &hid->inputs, list)
        if (hi->registered) {
            input_get_device(hi->input);
            input_unregister_device(hi->input);
        }
    cancel_work_sync(&hid->led_work);
    list_for_each_entry_safe(hi, tmp, &hid->inputs, list) {
        while (!list_empty(&hi->reports)) {
            r = list_first_entry(&hi->reports, struct hid_report, hidinput_list);
            list_del_init(&r->hidinput_list);
            for (unsigned int i = 0; i < r->maxfield; i++)
                r->field[i]->hidinput = NULL;
        }
        list_del(&hi->list);
        if (hi->registered)
            input_put_device(hi->input);
        else
            input_free_device(hi->input);
        kfree(hi);
    }
}
EXPORT_SYMBOL_GPL(hidinput_disconnect);

void hidinput_hid_event(struct hid_device *hid, struct hid_field *f,
                         struct hid_usage *u, s32 value)
{
    (void)hid;
    if (f->report_type != HID_INPUT_REPORT || !f->hidinput || !f->hidinput->registered || !u->type)
        return;
    struct input_dev *input = f->hidinput->input;
    if (u->hid == HID_GD_HATSWITCH) {
        static const s8 dirs[][2] = {
            { 0,-1 }, { 1,-1 }, { 1,0 }, { 1,1 }, { 0,1 }, { -1,1 }, { -1,0 }, { -1,-1 }, { 0,0 },
        };
        unsigned int dir = 8;
        if (value >= u->hat_min && value <= u->hat_max)
            dir = (value - u->hat_min) * 8 / (u->hat_max - u->hat_min + 1);
        input_report_abs(input, u->code, dirs[dir][0]);
        input_report_abs(input, u->code + 1, dirs[dir][1]);
        return;
    }
    if (u->type == EV_REL && (u->code == REL_WHEEL || u->code == REL_HWHEEL)) {
        int factor = u->resolution_multiplier > 0 ? u->resolution_multiplier : 1;
        s64 fine = (s64)value * 120 / factor;
        if (fine < INT32_MIN || fine > INT32_MAX)
            return;
        s64 total = u->wheel_accumulated + fine;
        u->wheel_accumulated = total % 120;
        input_report_rel(input, u->code, total / 120);
        input_report_rel(input, u->code == REL_WHEEL ? REL_WHEEL_HI_RES : REL_HWHEEL_HI_RES, fine);
        return;
    }
    if (u->type == EV_KEY) {
        if (!!value != test_bit(u->code, input->key))
            input_event(input, EV_MSC, MSC_SCAN, u->hid);
        value = !!value;
    } else if (u->type == EV_ABS && f->logical_minimum < f->logical_maximum &&
               (value < f->logical_minimum || value > f->logical_maximum)) {
        if (f->flags & HID_MAIN_ITEM_NULL_STATE)
            return;
        value = value < f->logical_minimum ? f->logical_minimum : f->logical_maximum;
    }
    input_event(input, u->type, u->code, value);
    if (u->type == EV_KEY && (f->flags & HID_MAIN_ITEM_RELATIVE))
        input_report_key(input, u->code, 0);
}
EXPORT_SYMBOL_GPL(hidinput_hid_event);

void hidinput_report_event(struct hid_device *hid, struct hid_report *report)
{
    if (hid->quirks & HID_QUIRK_NO_INPUT_SYNC)
        return;
    struct hid_input *hi;
    list_for_each_entry(hi, &hid->inputs, list)
        if (hi->registered && (!(hid->quirks & HID_QUIRK_INPUT_PER_APP) ||
                               hi->application == report->application))
            input_sync(hi->input);
}
EXPORT_SYMBOL_GPL(hidinput_report_event);
