/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/hid.h>
#include <linux/input/mt.h>
#include <linux/jiffies.h>
#include <linux/slab.h>

#define MT_MAX_MAXCONTACT 250
#define MT_INPUTMODE_TOUCHSCREEN 2
#define MT_INPUTMODE_TOUCHPAD 3
#define MT_BUTTONTYPE_CLICKPAD 0

/* Store pointers into the parsed report. The HID core updates the complete
 * set of fields before invoking .report, including packed bit arrays. */
struct mt_usages {
    unsigned int collection_index;
    s32 *contactid, *tip_state, *confidence, *inrange;
    s32 *x, *y, *pressure, *width, *height;
};

struct mt_contact {
    s32 id, x, y, pressure, width, height;
    bool active, palm;
};

struct mt_application {
    struct hid_input *hidinput;
    struct mt_contact *contacts;
    unsigned int num_received, num_expected, buttons;
    unsigned long expires;
    bool have_scan;
    u32 scan_time;
};

struct mt_report_data {
    struct mt_application *application;
    struct mt_usages *usages;
    unsigned int num_usages, max_usages;
    s32 *contact_count, *scantime, *buttons[8];
};

struct mt_device {
    unsigned int maxcontacts;
    bool is_buttonpad, touchpad;
    struct mt_report_data *reports[HID_MAX_IDS];
};

static bool mt_application(unsigned int app)
{
    return app == HID_DG_TOUCHSCREEN || app == HID_DG_TOUCHPAD;
}

static struct mt_usages *mt_get_usage(struct mt_report_data *rd, unsigned int collection)
{
    for (unsigned int i = 0; i < rd->num_usages; i++)
        if (rd->usages[i].collection_index == collection)
            return rd->usages + i;
    if (rd->num_usages == rd->max_usages)
        return NULL;
    struct mt_usages *usage = rd->usages + rd->num_usages++;
    usage->collection_index = collection;
    return usage;
}

static int mt_bind_usage(struct mt_report_data *rd, struct hid_field *f, unsigned int j)
{
    struct hid_usage *u = &f->usage[j];
    s32 *value = &f->value[j];
    if (u->hid == HID_DG_CONTACTCOUNT) {
        rd->contact_count = value;
        return 0;
    }
    if (u->hid == HID_DG_SCANTIME) {
        rd->scantime = value;
        return 0;
    }
    if ((u->hid & HID_USAGE_PAGE) == HID_UP_BUTTON) {
        unsigned int btn = (u->hid & HID_USAGE) - 1;
        if (btn < 8)
            rd->buttons[btn] = value;
        return 0;
    }
    s32 **target;
    struct mt_usages *us = mt_get_usage(rd, u->collection_index);
    if (!us)
        return -EINVAL;
    switch (u->hid) {
    case HID_DG_CONTACTID: target = &us->contactid; break;
    case HID_DG_TIPSWITCH: target = &us->tip_state; break;
    case HID_DG_CONFIDENCE: target = &us->confidence; break;
    case HID_DG_INRANGE: target = &us->inrange; break;
    case HID_GD_X: target = &us->x; break;
    case HID_GD_Y: target = &us->y; break;
    case HID_DG_TIPPRESSURE: target = &us->pressure; break;
    case HID_DG_WIDTH: target = &us->width; break;
    case HID_DG_HEIGHT: target = &us->height; break;
    default: return 0;
    }
    if (!*target)
        *target = value;
    return 0;
}

static int mt_prepare_report(struct hid_device *hid, struct hid_report *r)
{
    struct mt_device *td = hid_get_drvdata(hid);
    struct mt_report_data *rd = devm_kzalloc(&hid->dev, sizeof(*rd), GFP_KERNEL);
    if (!rd)
        return -ENOMEM;
    td->reports[r->id] = rd;
    rd->max_usages = hid->maxcollection ?: 1;
    rd->usages = devm_kcalloc(&hid->dev, rd->max_usages, sizeof(*rd->usages), GFP_KERNEL);
    if (!rd->usages)
        return -ENOMEM;
    for (unsigned int i = 0; i < r->maxfield; i++) {
        struct hid_field *f = r->field[i];
        if (f->flags & HID_MAIN_ITEM_CONSTANT)
            continue;
        for (unsigned int j = 0; j < f->report_count; j++) {
            int ret = mt_bind_usage(rd, f, j);
            if (ret)
                return ret;
        }
    }
    unsigned int n = 0;
    for (unsigned int i = 0; i < rd->num_usages; i++)
        if (rd->usages[i].x && rd->usages[i].y && rd->usages[i].contactid)
            rd->usages[n++] = rd->usages[i];
    rd->num_usages = n;
    return 0;
}

/* Read the complete feature before editing InputMode. Other nibbles may
 * contain DeviceIndex, switch state or vendor-defined configuration. */
static int mt_set_modes(struct hid_device *hid, bool recovering)
{
    struct mt_device *td = hid_get_drvdata(hid);
    struct hid_report *r;
    list_for_each_entry(r, &hid->report_enum[HID_FEATURE_REPORT].report_list, list) {
        bool useful = false, input_mode = false, write = false;
        for (unsigned int i = 0; i < r->maxfield; i++)
            for (unsigned int j = 0; j < r->field[i]->report_count; j++) {
                u32 usage = r->field[i]->usage[j].hid;
                if (usage == HID_DG_INPUTMODE)
                    input_mode = true;
                if (usage == HID_DG_CONTACTMAX || usage == HID_DG_BUTTONTYPE || usage == 0xff0000c5)
                    useful = true;
            }
        if (!input_mode && (recovering || !useful))
            continue;
        u8 *buf = hid_alloc_report_buf(r, GFP_KERNEL);
        if (!buf)
            return -ENOMEM;
        /* raw_request always has a report number byte, even when it is zero. */
        unsigned int len = hid_report_len(r) + !r->id;
        int got = hid_hw_raw_request(hid, r->id, buf, len, r->type, HID_REQ_GET_REPORT);
        bool valid = got == (int)len && buf[0] == r->id;
        u8 *data = buf + 1;
        int ret = 0;
        for (unsigned int i = 0; i < r->maxfield; i++) {
            struct hid_field *f = r->field[i];
            for (unsigned int j = 0; j < f->report_count; j++) {
                unsigned int pos = f->report_offset + f->report_size * j;
                u32 value = valid ? hid_field_extract(hid, data, pos, f->report_size) : 0;
                switch (f->usage[j].hid) {
                case HID_DG_CONTACTMAX:
                    if (!value)
                        value = f->logical_maximum;
                    if (!recovering && value <= MT_MAX_MAXCONTACT)
                        td->maxcontacts = value;
                    break;
                case HID_DG_BUTTONTYPE:
                    if (!recovering && valid && value == MT_BUTTONTYPE_CLICKPAD)
                        td->is_buttonpad = true;
                    break;
                case HID_DG_INPUTMODE:
                    if (!valid && (r->maxfield != 1 || f->report_count != 1)) {
                        /* Cannot modify a composite report without its other values. */
                        ret = got < 0 ? got : -EPROTO;
                        break;
                    }
                    buf[0] = r->id;
                    value = td->touchpad ? MT_INPUTMODE_TOUCHPAD : MT_INPUTMODE_TOUCHSCREEN;
                    for (unsigned int b = 0; b < f->report_size; b++) {
                        u8 *byte = data + (pos + b) / 8;
                        u8 mask = BIT((pos + b) % 8);
                        if (b < 32 && (value & BIT(b)))
                            *byte |= mask;
                        else
                            *byte &= ~mask;
                    }
                    write = true;
                    break;
                }
            }
        }
        if (!ret && write) {
            ret = hid_hw_raw_request(hid, r->id, buf, len, r->type, HID_REQ_SET_REPORT);
            if (ret >= 0 && ret != (int)len)
                ret = -EIO;
            if (ret < 0 && !recovering)
                dev_err(&hid->dev, "SET_REPORT 0x%02x for InputMode failed: %d\n", r->id, ret);
        } else if (ret && !recovering) {
            dev_warn(&hid->dev, "GET_REPORT 0x%02x for InputMode failed: %d\n", r->id, ret);
            /* A device already in multitouch mode can still report input. */
            ret = 0;
        }
        kfree(buf);
        if (ret < 0)
            return ret;
    }
    return 0;
}

static int mt_input_mapping(struct hid_device *hid, struct hid_input *hi, struct hid_field *field,
                             struct hid_usage *u, unsigned long **bits, int *max)
{
    (void)hid;
    if (!mt_application(field->application))
        return field->application == HID_GD_MOUSE ? -1 : 0;
    unsigned int code;
    switch (u->hid) {
    case HID_GD_X: code = ABS_MT_POSITION_X; break;
    case HID_GD_Y: code = ABS_MT_POSITION_Y; break;
    case HID_DG_TIPPRESSURE: code = ABS_MT_PRESSURE; break;
    case HID_DG_WIDTH: code = ABS_MT_TOUCH_MAJOR; break;
    case HID_DG_HEIGHT: code = ABS_MT_TOUCH_MINOR; break;
    case HID_DG_CONFIDENCE:
        input_set_abs_params(hi->input, ABS_MT_TOOL_TYPE, 0, MT_TOOL_PALM, 0, 0);
        return -1;
    default:
        return (u->hid & HID_USAGE_PAGE) == HID_UP_BUTTON ? 0 : -1;
    }
    hid_map_usage(hi, u, bits, max, EV_ABS, code);
    return 1;
}

static int mt_input_configured(struct hid_device *hid, struct hid_input *hi)
{
    if (!mt_application(hi->application))
        return 0;
    struct mt_device *td = hid_get_drvdata(hid);
    struct mt_application *app = devm_kzalloc(&hid->dev, sizeof(*app), GFP_KERNEL);
    if (!app)
        return -ENOMEM;
    app->hidinput = hi;
    struct hid_report *r;
    unsigned int n = 0;
    list_for_each_entry(r, &hi->reports, hidinput_list) {
        struct mt_report_data *rd = td->reports[r->id];
        if (r->type != HID_INPUT_REPORT || !rd)
            continue;
        rd->application = app;
        if (n < rd->num_usages)
            n = rd->num_usages;
    }
    if (!n)
        return 0;
    unsigned int count = td->maxcontacts ?: (n < 10 ? 10 : n);
    if (count > MT_MAX_MAXCONTACT)
        count = MT_MAX_MAXCONTACT;
    app->contacts = devm_kcalloc(&hid->dev, count, sizeof(*app->contacts), GFP_KERNEL);
    if (!app->contacts)
        return -ENOMEM;
    bool pad = hi->application == HID_DG_TOUCHPAD;
    if (pad && td->is_buttonpad)
        set_bit(INPUT_PROP_BUTTONPAD, hi->input->propbit);
    return input_mt_init_slots(hi->input, count,
                               (pad ? INPUT_MT_POINTER : INPUT_MT_DIRECT) | INPUT_MT_DROP_UNUSED);
}

static void mt_emit_frame(struct mt_application *app)
{
    struct input_dev *input = app->hidinput->input;
    for (unsigned int i = 0; i < app->num_received; i++) {
        struct mt_contact *c = app->contacts + i;
        if (!c->active)
            continue;
        int slot = input_mt_get_slot_by_key(input, c->id);
        if (slot < 0)
            continue;
        input_mt_slot(input, slot);
        input_mt_report_slot_state(input, c->palm ? MT_TOOL_PALM : MT_TOOL_FINGER, true);
        input_report_abs(input, ABS_MT_POSITION_X, c->x);
        input_report_abs(input, ABS_MT_POSITION_Y, c->y);
        input_report_abs(input, ABS_MT_PRESSURE, c->pressure);
        input_report_abs(input, ABS_MT_TOUCH_MAJOR, c->width > c->height ? c->width : c->height);
        input_report_abs(input, ABS_MT_TOUCH_MINOR, c->width < c->height ? c->width : c->height);
    }
    input_mt_sync_frame(input);
}

static bool mt_valid_pos(const struct input_absinfo *axis, s32 value)
{
    return value >= axis->minimum && value <= axis->maximum;
}

static void mt_report(struct hid_device *hid, struct hid_report *report)
{
    struct mt_device *td = hid_get_drvdata(hid);
    if (report->type != HID_INPUT_REPORT)
        return;
    struct mt_report_data *rd = td->reports[report->id];
    if (!rd) {
        if (report->maxfield && report->field[0]->hidinput && report->field[0]->hidinput->registered)
            input_sync(report->field[0]->hidinput->input);
        return;
    }
    struct mt_application *app = rd->application;
    if (!app || !app->hidinput->registered)
        return;
    struct input_dev *input = app->hidinput->input;
    unsigned int buttons = 0;
    for (unsigned int i = 0; i < 8; i++)
        if (rd->buttons[i] && *rd->buttons[i])
            buttons |= BIT(i);
    if (!rd->num_usages || !input->mt)
        goto sync_buttons;
    unsigned int count = rd->contact_count ? (u32)*rd->contact_count : rd->num_usages;
    unsigned int scan = rd->scantime ? (u32)*rd->scantime : 0;
    bool same_scan = rd->scantime && app->have_scan && app->scan_time == scan;
    if (count > (unsigned int)input->mt->num_slots)
        goto discard;
    if (count) {
        app->num_received = 0;
        app->num_expected = count;
        app->expires = jiffies + msecs_to_jiffies(100);
        app->buttons = buttons;
    } else if (app->num_expected) {
        if (time_after(jiffies, app->expires) || (rd->scantime && !same_scan))
            goto discard;
        app->buttons |= buttons;
    } else if (same_scan) {
        goto sync_buttons;
    } else {
        app->buttons = buttons;
    }
    app->have_scan = !!rd->scantime;
    app->scan_time = scan;
    for (unsigned int i = 0; i < rd->num_usages && app->num_received < app->num_expected; i++) {
        struct mt_usages *us = rd->usages + i;
        struct mt_contact *c = app->contacts + app->num_received;
        c->active = us->tip_state ? *us->tip_state : !us->inrange || *us->inrange;
        c->id = *us->contactid;
        c->x = *us->x;
        c->y = *us->y;
        c->palm = us->confidence && !*us->confidence;
        c->pressure = us->pressure ? *us->pressure : 0;
        c->width = us->width ? *us->width : 0;
        c->height = us->height ? *us->height : 0;
        if (c->active) {
            if (!mt_valid_pos(input->absinfo + ABS_MT_POSITION_X, c->x) ||
                !mt_valid_pos(input->absinfo + ABS_MT_POSITION_Y, c->y))
                goto discard;
            for (unsigned int j = 0; j < app->num_received; j++)
                if (app->contacts[j].active && app->contacts[j].id == c->id)
                    goto discard;
        }
        app->num_received++;
    }
    if (app->num_received < app->num_expected)
        return;
    mt_emit_frame(app);
    app->num_received = app->num_expected = 0;
    buttons = app->buttons;
sync_buttons:
    for (unsigned int i = 0; i < 8; i++)
        if (rd->buttons[i])
            input_report_key(input, BTN_LEFT + i, buttons & BIT(i));
    input_sync(input);
    return;
discard:
    app->num_received = app->num_expected = 0;
    app->have_scan = false;
}

static int mt_event(struct hid_device *hid, struct hid_field *field, struct hid_usage *u, s32 value)
{
    (void)hid;
    (void)u;
    (void)value;
    return mt_application(field->application);
}

static int mt_raw_event(struct hid_device *hid, struct hid_report *r, u8 *data, int size)
{
    (void)hid;
    (void)data;
    if (r->type == HID_INPUT_REPORT && mt_application(r->application) && size < (int)hid_report_len(r))
        return -EMSGSIZE;
    return 0;
}

static void mt_reset_contacts(struct hid_device *hid)
{
    struct mt_device *td = hid_get_drvdata(hid);
    struct hid_input *hi;

    list_for_each_entry(hi, &hid->inputs, list) {
        if (!hi->registered || !mt_application(hi->application))
            continue;
        struct hid_report *r;
        list_for_each_entry(r, &hi->reports, hidinput_list) {
            struct mt_report_data *rd = td->reports[r->id];
            if (!rd || !rd->application)
                continue;
            struct mt_application *app = rd->application;
            app->num_received = app->num_expected = app->buttons = 0;
            app->have_scan = false;
        }
        struct input_dev *input = hi->input;
        /* An empty frame releases slots through INPUT_MT_DROP_UNUSED. */
        input_mt_sync_frame(input);
        for (unsigned int i = 0; i < 8; ++i)
            if (test_bit(BTN_LEFT + i, input->keybit))
                input_report_key(input, BTN_LEFT + i, false);
        input_sync(input);
    }
}

static int mt_reset_resume(struct hid_device *hid)
{
    mt_reset_contacts(hid);
    return mt_set_modes(hid, true);
}

static int mt_probe(struct hid_device *hid, const struct hid_device_id *id)
{
    (void)id;
    struct mt_device *td = devm_kzalloc(&hid->dev, sizeof(*td), GFP_KERNEL);
    if (!td)
        return -ENOMEM;
    hid_set_drvdata(hid, td);
    hid->quirks |= HID_QUIRK_NO_INPUT_SYNC | HID_QUIRK_INPUT_PER_APP;
    int ret = hid_parse(hid);
    if (ret)
        return ret;
    struct hid_report *r;
    list_for_each_entry(r, &hid->report_enum[HID_INPUT_REPORT].report_list, list) {
        if (!mt_application(r->application))
            continue;
        if (r->application == HID_DG_TOUCHPAD)
            td->touchpad = true;
        ret = mt_prepare_report(hid, r);
        if (ret)
            return ret;
    }
    ret = mt_set_modes(hid, false);
    return ret ?: hid_hw_start(hid, HID_CONNECT_DEFAULT);
}

static const struct hid_device_id mt_devices[] = {
    { HID_DEVICE(HID_BUS_ANY, HID_GROUP_MULTITOUCH, HID_ANY_ID, HID_ANY_ID) },
    { HID_DEVICE(HID_BUS_ANY, HID_GROUP_MULTITOUCH_WIN_8, HID_ANY_ID, HID_ANY_ID) },
    {}
};
MODULE_DEVICE_TABLE(hid, mt_devices);

static struct hid_driver mt_driver = {
    .name = "hid-multitouch", .id_table = mt_devices, .probe = mt_probe,
    .reset_resume = mt_reset_resume,
    .input_mapping = mt_input_mapping, .input_configured = mt_input_configured,
    .event = mt_event, .raw_event = mt_raw_event, .report = mt_report,
};
module_hid_driver(mt_driver);
