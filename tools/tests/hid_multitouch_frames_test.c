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

/* The frame fixture enters after transport probe and input registration. */
int __hid_register_driver(struct hid_driver *driver, struct module *owner, const char *name)
{ (void)driver; (void)owner; (void)name; abort(); }
void hid_unregister_driver(struct hid_driver *driver) { (void)driver; abort(); }
void *devm_kmalloc(struct device *dev, size_t size, gfp_t flags)
{ (void)dev; (void)size; (void)flags; abort(); }
int hid_open_report(struct hid_device *dev) { (void)dev; abort(); }
u8 *hid_alloc_report_buf(struct hid_report *report, gfp_t flags)
{ (void)report; (void)flags; abort(); }
int hid_hw_raw_request(struct hid_device *dev, unsigned char id, u8 *buf, size_t len,
                       unsigned char type, enum hid_class_request operation)
{ (void)dev; (void)id; (void)buf; (void)len; (void)type; (void)operation; abort(); }
u32 hid_field_extract(const struct hid_device *dev, u8 *buf, unsigned int offset, unsigned int bits)
{ (void)dev; (void)buf; (void)offset; (void)bits; abort(); }
int hid_hw_start(struct hid_device *dev, unsigned int mask) { (void)dev; (void)mask; abort(); }
void kernel_free(void *ptr) { (void)ptr; abort(); }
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
    struct hid_input hidinput = {.input = &input, .registered = true};
    struct mt_contact pending[4];
    struct mt_application app = {.hidinput = &hidinput, .contacts = pending};
    s32 count = 3, scan = 17, button = 1;
    struct mt_report_data data = {
        .application = &app, .usages = usages, .num_usages = ARRAY_SIZE(usages),
        .contact_count = &count, .scantime = &scan, .buttons = {&button},
    };
    struct mt_device device = {.reports = {[5] = &data}};
    struct hid_device hid = {0};
    hid_set_drvdata(&hid, &device);
    struct hid_report report = {.type = HID_INPUT_REPORT, .id = 5,
        .application = HID_DG_TOUCHPAD, .size = 128};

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
    puts("HID multitouch: hybrid frames, palm classification, release, and invalid continuations passed");
}
