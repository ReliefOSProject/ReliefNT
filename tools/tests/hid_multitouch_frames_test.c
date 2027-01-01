/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <linux/array_size.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../drivers/hid/hid-multitouch.c"

static struct input_absinfo axes[ABS_CNT] = {
    [ABS_MT_POSITION_X] = {.maximum = 4095},
    [ABS_MT_POSITION_Y] = {.maximum = 4095},
};
static struct input_mt slots = {.num_slots = 4};
static struct input_dev input = {.absinfo = axes, .mt = &slots};
static uint64_t ticks;
static unsigned int frames, syncs, contacts, palms;
static int last_button;
static int seen_ids[4];
static unsigned int current_slot;
static unsigned int mode_reads, mode_writes;
static int mode_read_error;

/* The frame fixture enters after transport probe and input registration. */
int __hid_register_driver(struct hid_driver *driver, struct module *owner, const char *name)
{ (void)driver; (void)owner; (void)name; abort(); }
void hid_unregister_driver(struct hid_driver *driver) { (void)driver; abort(); }
void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags)
{ (void)dev; (void)size; (void)flags; abort(); }
int hid_open_report(struct hid_device *dev) { (void)dev; abort(); }
u8 *hid_alloc_report_buf(struct hid_report *report, gfp_t flags)
{
    assert(report->type == HID_FEATURE_REPORT && flags == GFP_KERNEL);
    return calloc(1, hid_report_len(report) + 7);
}

int hid_hw_raw_request(struct hid_device *dev, unsigned char id, u8 *buf, size_t len,
                       unsigned char type, enum hid_class_request operation)
{
    assert(dev->bus == BUS_I2C && id == 0 && len == 2 && type == HID_FEATURE_REPORT);
    assert(buf[0] == id);
    if (operation == HID_REQ_GET_REPORT) {
        ++mode_reads;
        buf[1] = 0xa0;
        return mode_read_error ?: (int)len;
    }
    assert(operation == HID_REQ_SET_REPORT && buf[1] == 0xa3);
    ++mode_writes;
    return len;
}

u32 hid_field_extract(const struct hid_device *dev, u8 *buf, unsigned int offset, unsigned int bits)
{
    assert(dev->bus == BUS_I2C && offset < 8 && bits == 4);
    return (buf[0] >> offset) & 0x0f;
}

int hid_hw_start(struct hid_device *dev, unsigned int mask) { (void)dev; (void)mask; abort(); }
void kernel_free(void *ptr) { free(ptr); }
void _dev_err(const struct device *dev, const char *fmt, ...)
{ (void)dev; (void)fmt; abort(); }
void _dev_warn(const struct device *dev, const char *fmt, ...)
{ (void)dev; (void)fmt; abort(); }
void input_set_abs_params(struct input_dev *dev, unsigned int code, int min, int max, int fuzz, int flat)
{ (void)dev; (void)code; (void)min; (void)max; (void)fuzz; (void)flat; abort(); }
int input_mt_init_slots(struct input_dev *dev, unsigned int count, unsigned int flags)
{ (void)dev; (void)count; (void)flags; abort(); }

uint64_t time_ticks(void) { return ticks; }

int input_mt_get_slot_by_key(struct input_dev *dev, int key)
{
    assert(dev == &input && contacts < ARRAY_SIZE(seen_ids));
    seen_ids[contacts] = key;
    return contacts;
}

bool input_mt_report_slot_state(struct input_dev *dev, unsigned int tool, bool active)
{
    assert(dev == &input && active && current_slot == contacts);
    assert(tool == MT_TOOL_FINGER || tool == MT_TOOL_PALM);
    palms += tool == MT_TOOL_PALM;
    ++contacts;
    return true;
}

void input_mt_sync_frame(struct input_dev *dev)
{
    assert(dev == &input);
    ++frames;
}

void input_event(struct input_dev *dev, unsigned int type, unsigned int code, int value)
{
    assert(dev == &input);
    if (type == EV_ABS && code == ABS_MT_SLOT) {
        assert(value >= 0 && value < slots.num_slots);
        current_slot = value;
    } else if (type == EV_SYN) {
        assert(code == SYN_REPORT && value == 0);
        ++syncs;
    } else if (type == EV_KEY) {
        assert(code == BTN_LEFT);
        last_button = value;
    } else {
        assert(type == EV_ABS && code >= ABS_MT_TOUCH_MAJOR && code <= ABS_MT_PRESSURE);
    }
}

struct sample {
    s32 id, x, y, tip, confidence;
};

int main(void)
{
    struct sample samples[2] = {{7, 1, 2, 1, 1}, {3, 3, 4, 1, 0}};
    struct mt_usages usages[2];
    for (unsigned int i = 0; i < ARRAY_SIZE(usages); ++i) {
        struct sample *sample = &samples[i];
        usages[i] = (struct mt_usages){
            .contactid = &sample->id, .x = &sample->x, .y = &sample->y,
            .tip_state = &sample->tip, .confidence = &sample->confidence,
        };
    }
    struct hid_input hidinput = {.input = &input, .registered = true, .application = HID_DG_TOUCHPAD};
    struct mt_contact pending[4];
    struct mt_application app = {.hidinput = &hidinput, .contacts = pending};
    s32 count = 3, scan = 17, button = 1;
    struct mt_report_data data = {
        .application = &app, .usages = usages, .num_usages = ARRAY_SIZE(usages),
        .contact_count = &count, .scantime = &scan, .buttons = {&button},
    };
    struct mt_device device = {.touchpad = true, .reports = {[5] = &data}};
    struct hid_device hid = {.bus = BUS_I2C};
    INIT_LIST_HEAD(&hid.inputs);
    INIT_LIST_HEAD(&hidinput.reports);
    list_add_tail(&hidinput.list, &hid.inputs);
    hid_set_drvdata(&hid, &device);
    struct hid_report report = {.type = HID_INPUT_REPORT, .id = 5,
        .application = HID_DG_TOUCHPAD, .size = 128};
    list_add_tail(&report.hidinput_list, &hidinput.reports);

    assert(mt_raw_event(&hid, &report, NULL, 2) == -EMSGSIZE);
    mt_report(&hid, &report);
    assert(app.num_received == 2 && !frames && !syncs);
    samples[0].id = 6;
    count = button = 0;
    mt_report(&hid, &report);
    assert(frames == 1 && syncs == 1 && last_button == 1);
    assert(contacts == 3 && palms == 1 && seen_ids[0] == 7 && seen_ids[1] == 3 && seen_ids[2] == 6);

    mt_report(&hid, &report);
    assert(frames == 1 && syncs == 2 && last_button == 0);
    ++scan;
    contacts = 0;
    mt_report(&hid, &report);
    assert(frames == 2 && syncs == 3 && !contacts);

    count = 3;
    mt_report(&hid, &report);
    count = 0;
    mt_report(&hid, &report); /* The continuation repeats a contact ID. */
    assert(!app.num_expected && frames == 2 && syncs == 3);

    count = 3;
    mt_report(&hid, &report);
    ticks = app.expires + 1;
    count = 0;
    samples[0].id = 9;
    mt_report(&hid, &report);
    assert(!app.num_expected && frames == 2 && syncs == 3);

    count = 3;
    mt_report(&hid, &report);
    ++scan;
    count = 0;
    mt_report(&hid, &report);
    assert(!app.num_expected && frames == 2 && syncs == 3);

    count = 1;
    samples[0].x = 4096;
    mt_report(&hid, &report);
    assert(!app.num_expected && frames == 2 && syncs == 3);
    count = 5;
    mt_report(&hid, &report);
    assert(!app.num_expected && frames == 2 && syncs == 3);

    struct hid_usage mode_usages[] = {{.hid = HID_DG_INPUTMODE}, {.hid = 0xff000001}};
    struct hid_field mode = {.usage = mode_usages, .report_count = 2, .report_size = 4};
    struct hid_report feature = {
        .type = HID_FEATURE_REPORT, .maxfield = 1, .size = 8, .field = {&mode},
    };
    struct list_head *features = &hid.report_enum[HID_FEATURE_REPORT].report_list;
    INIT_LIST_HEAD(features);
    list_add_tail(&feature.list, features);
    set_bit(BTN_LEFT, input.keybit);
    app.num_expected = 3;
    app.num_received = 2;
    app.buttons = 1;
    app.have_scan = true;
    last_button = 1;

    mode_read_error = -ETIMEDOUT;
    assert(mt_driver.reset_resume(&hid) == -ETIMEDOUT && mode_reads == 1 && mode_writes == 0);
    assert(!app.num_expected && !app.num_received && !app.buttons && !app.have_scan);
    assert(frames == 3 && syncs == 4 && last_button == 0);

    mode_read_error = 0;
    assert(!mt_driver.reset_resume(&hid) && mode_reads == 2 && mode_writes == 1);
    puts("HID multitouch: hybrid frames, contact release, invalid continuations and mode recovery passed");
}
