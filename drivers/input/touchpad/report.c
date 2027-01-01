/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/* HID Usage Tables, Digitizers and Generic Desktop pages. */
#define USAGE_TOUCHPAD      0x000d0005u
#define USAGE_CONFIGURATION 0x000d000eu
#define USAGE_FINGER        0x000d0022u
#define USAGE_TIP           0x000d0042u
#define USAGE_CONFIDENCE    0x000d0047u
#define USAGE_CONTACT_ID    0x000d0051u
#define USAGE_INPUT_MODE    0x000d0052u
#define USAGE_COUNT         0x000d0054u
#define USAGE_COUNT_MAX     0x000d0055u
#define USAGE_SCAN_TIME     0x000d0056u
#define USAGE_BUTTON_TYPE   0x000d0059u
#define USAGE_X             0x00010030u
#define USAGE_Y             0x00010031u
#define USAGE_BUTTON(n)     (0x00090000u | (n))
#define HID_MAX_BITS        ((HID_I2C_PACKET_MAX - 2u) * 8u)
#define HID_FRAME_MS        100u

enum hid_item_type { MAIN, GLOBAL, LOCAL };
enum hid_main_tag { INPUT = 8, OUTPUT, COLLECTION, FEATURE, END_COLLECTION };
enum hid_global_tag {
    USAGE_PAGE, LOGICAL_MIN, LOGICAL_MAX, PHYSICAL_MIN, PHYSICAL_MAX,
    UNIT_EXPONENT, UNIT, REPORT_SIZE, REPORT_ID, REPORT_COUNT, PUSH, POP,
};
enum hid_local_tag { USAGE, USAGE_MIN, USAGE_MAX };

struct hid_globals {
    uint32_t page, size, count, unit;
    int32_t minimum, maximum, physical_minimum, physical_maximum;
    int8_t exponent;
    uint8_t id;
};

struct hid_locals {
    uint32_t usages[32], minimum, maximum;
    unsigned count;
    bool has_minimum, has_maximum;
};

struct hid_collection {
    uint32_t application;
    uint16_t finger;
};

struct hid_parser {
    struct hid_globals global, stack[8];
    struct hid_locals local;
    struct hid_collection collections[16];
    uint16_t input_bits[256], feature_bits[256], feature_values[256];
    unsigned pushed, depth;
    uint16_t finger_id;
    bool numbered_input;
};

static int32_t signed_bits(uint32_t value, unsigned bits)
{
    if (!bits || bits == 32) return (int32_t)value;
    uint32_t sign = 1u << (bits - 1);
    return (int32_t)((value ^ sign) - sign);
}

static uint32_t hid_usage(const struct hid_parser *parser, uint32_t value, unsigned bytes)
{
    return bytes == 4 ? value : (parser->global.page << 16) | value;
}

static uint32_t field_usage(const struct hid_locals *local, uint32_t index)
{
    if (index < local->count) return local->usages[index];
    if (local->has_minimum && local->has_maximum && local->minimum <= local->maximum) {
        index -= local->count;
        if (index <= local->maximum - local->minimum)
            return local->minimum + index;
        return local->maximum;
    }
    return local->count ? local->usages[local->count - 1] : 0;
}

static bool parse_global(struct hid_parser *p, unsigned tag, uint32_t value, unsigned bytes)
{
    struct hid_globals *g = &p->global;
    switch (tag) {
    case USAGE_PAGE:
        if (value > UINT16_MAX) return false;
        g->page = value;
        break;
    case LOGICAL_MIN: g->minimum = signed_bits(value, 8u * bytes); break;
    case LOGICAL_MAX:
        g->maximum = g->minimum < 0 ? signed_bits(value, 8u * bytes) : (int32_t)value;
        break;
    case PHYSICAL_MIN: g->physical_minimum = signed_bits(value, 8u * bytes); break;
    case PHYSICAL_MAX:
        g->physical_maximum = g->physical_minimum < 0 ?
            signed_bits(value, 8u * bytes) : (int32_t)value;
        break;
    case UNIT_EXPONENT: g->exponent = signed_bits(value & 15u, 4); break;
    case UNIT: g->unit = value; break;
    case REPORT_SIZE: g->size = value; break;
    case REPORT_COUNT: g->count = value; break;
    case REPORT_ID:
        if (!value || value > UINT8_MAX) return false;
        g->id = value;
        break;
    case PUSH:
        if (p->pushed == sizeof(p->stack) / sizeof(p->stack[0])) return false;
        p->stack[p->pushed++] = *g;
        break;
    case POP:
        if (!p->pushed) return false;
        *g = p->stack[--p->pushed];
        break;
    }
    return true;
}

static bool parse_local(struct hid_parser *p, unsigned tag, uint32_t value, unsigned bytes)
{
    struct hid_locals *local = &p->local;
    uint32_t usage = hid_usage(p, value, bytes);
    switch (tag) {
    case USAGE:
        if (local->count == sizeof(local->usages) / sizeof(local->usages[0])) return false;
        local->usages[local->count++] = usage;
        break;
    case USAGE_MIN: local->minimum = usage; local->has_minimum = true; break;
    case USAGE_MAX: local->maximum = usage; local->has_maximum = true; break;
    }
    return true;
}

static bool start_collection(struct hid_parser *p, uint32_t type)
{
    if (p->depth == sizeof(p->collections) / sizeof(p->collections[0]))
        return false;
    struct hid_collection parent = p->depth ? p->collections[p->depth - 1] :
                                              (struct hid_collection){0};
    uint32_t usage = field_usage(&p->local, 0);
    if (type == 1) parent = (struct hid_collection){.application = usage};
    if (parent.application == USAGE_TOUCHPAD && usage == USAGE_FINGER)
        parent.finger = ++p->finger_id;
    p->collections[p->depth++] = parent;
    return true;
}

static struct hid_touch_report *find_report(struct hid_touch_layout *layout, uint8_t id)
{
    for (unsigned i = 0; i < layout->report_count; ++i)
        if (layout->reports[i].id == id) return &layout->reports[i];
    if (layout->report_count == HID_TOUCHPAD_REPORTS) return NULL;
    struct hid_touch_report *report = &layout->reports[layout->report_count++];
    report->id = id;
    return report;
}

static struct hid_finger *find_finger(struct hid_touch_report *report, uint16_t collection)
{
    for (unsigned i = 0; i < report->finger_count; ++i)
        if (report->fingers[i].collection == collection) return &report->fingers[i];
    if (report->finger_count == INPUT_TOUCHPAD_SLOTS) return NULL;
    struct hid_finger *finger = &report->fingers[report->finger_count++];
    finger->collection = collection;
    return finger;
}

static bool set_axis(struct input_absinfo *axis, const struct hid_globals *g)
{
    if (g->minimum >= g->maximum) return false;
    uint32_t resolution = 0;
    if (g->physical_maximum > g->physical_minimum && (g->unit == 0x11 || g->unit == 0x13)) {
        /* HID SI-linear uses centimeters, English-linear uses inches. Use
         * tenths of a millimeter so the conversion does not need floating point. */
        uint64_t logical = ((int64_t)g->maximum - g->minimum) * 10u;
        uint64_t physical = ((int64_t)g->physical_maximum - g->physical_minimum) *
                            (g->unit == 0x11 ? 100u : 254u);
        for (int exp = g->exponent; exp < 0; ++exp) logical *= 10;
        for (int exp = g->exponent; exp > 0; --exp) physical *= 10;
        uint64_t quotient = (logical + physical / 2) / physical;
        if (quotient <= INT32_MAX) resolution = quotient;
    }
    if (axis->minimum != axis->maximum)
        return axis->minimum == g->minimum && axis->maximum == g->maximum &&
               axis->resolution == (int32_t)resolution;
    *axis = (struct input_absinfo){.minimum = g->minimum, .maximum = g->maximum,
                                  .resolution = resolution};
    return true;
}

static bool parse_input(struct hid_touch_layout *layout, const struct hid_globals *g,
                        uint16_t collection, uint32_t usage, struct hid_field field)
{
    if (collection ? usage != USAGE_X && usage != USAGE_Y && usage != USAGE_TIP &&
                     usage != USAGE_CONTACT_ID && usage != USAGE_CONFIDENCE :
                     usage != USAGE_COUNT && usage != USAGE_SCAN_TIME &&
                     (usage < USAGE_BUTTON(1) || usage > USAGE_BUTTON(3)))
        return true;
    if (!field.width || g->size > 32 || (field.is_signed && usage != USAGE_X && usage != USAGE_Y))
        return false;
    struct hid_touch_report *report = find_report(layout, g->id);
    if (!report) return false;
    if (!collection) {
        if (usage == USAGE_COUNT) {
            if (report->count.width || g->maximum < 1) return false;
            report->count = field;
            report->contact_limit = g->maximum > (int32_t)INPUT_TOUCHPAD_SLOTS ?
                INPUT_TOUCHPAD_SLOTS : (uint8_t)g->maximum;
        } else if (usage == USAGE_SCAN_TIME) {
            report->scan_time = field;
        } else {
            report->buttons[usage - USAGE_BUTTON(1)] = field;
        }
        return true;
    }
    struct hid_finger *finger = find_finger(report, collection);
    if (!finger) return false;
    switch (usage) {
    case USAGE_TIP: finger->tip = field; break;
    case USAGE_CONTACT_ID: finger->id = field; break;
    case USAGE_CONFIDENCE: finger->confidence = field; layout->confidence = true; break;
    case USAGE_X:
        if (!finger->x.width && !set_axis(&layout->x, g)) return false;
        if (!finger->x.width) finger->x = field;
        break;
    case USAGE_Y:
        if (!finger->y.width && !set_axis(&layout->y, g)) return false;
        if (!finger->y.width) finger->y = field;
        break;
    }
    return true;
}

static bool parse_feature(struct hid_touch_layout *layout, const struct hid_globals *g,
                          uint32_t application, uint32_t usage, struct hid_field field)
{
    struct hid_feature *feature;
    if (usage == USAGE_INPUT_MODE &&
        (application == USAGE_TOUCHPAD || application == USAGE_CONFIGURATION)) {
        if (g->minimum > 3 || g->maximum < 3) return false;
        feature = &layout->mode;
    } else if (application == USAGE_TOUCHPAD && usage == USAGE_COUNT_MAX) {
        feature = &layout->maximum;
    } else if (application == USAGE_TOUCHPAD && usage == USAGE_BUTTON_TYPE) {
        feature = &layout->button_type;
    } else {
        return true;
    }
    if (feature->field.width || !field.width || g->size > 32 || field.is_signed)
        return false;
    *feature = (struct hid_feature){.id = g->id, .field = field};
    return true;
}

static bool parse_fields(struct hid_parser *p, struct hid_touch_layout *layout,
                         unsigned tag, uint32_t flags)
{
    if (!p->depth) return false;
    const struct hid_globals *g = &p->global;
    uint16_t *offset = tag == INPUT ? &p->input_bits[g->id] : &p->feature_bits[g->id];
    if (g->count > HID_MAX_BITS || g->size > HID_MAX_BITS ||
        g->count * g->size > HID_MAX_BITS - *offset)
        return false;
    uint16_t start = *offset;
    *offset += g->count * g->size;
    if (tag == INPUT && g->id) p->numbered_input = true;
    if (flags & 1u) return true; /* Constant (padding). */
    if (tag == FEATURE) p->feature_values[g->id] += g->count ? g->count : 1;
    if (!(flags & 2u) || !g->size) return true; /* Variable fields only. */
    const struct hid_collection *collection = &p->collections[p->depth - 1];
    for (unsigned index = 0; index < g->count; ++index) {
        struct hid_field field = {.bit = start + index * g->size,
                                  .width = g->size <= 32 ? g->size : 0,
                                  .is_signed = g->minimum < 0};
        uint32_t usage = field_usage(&p->local, index);
        if (tag == INPUT && collection->application == USAGE_TOUCHPAD) {
            if (!parse_input(layout, g, collection->finger, usage, field)) return false;
        } else if (tag == FEATURE &&
                   !parse_feature(layout, g, collection->application, usage, field)) {
            return false;
        }
    }
    return true;
}

static bool finish_layout(const struct hid_parser *p, struct hid_touch_layout *layout)
{
    bool has_fingers = false;
    if (p->depth || p->pushed || (p->numbered_input && p->input_bits[0])) return false;
    for (unsigned n = 0; n < layout->report_count; ++n) {
        struct hid_touch_report *report = &layout->reports[n];
        report->bytes = (p->input_bits[report->id] + 7u) / 8u + (report->id != 0);
        for (unsigned i = 0; i < report->finger_count; ++i) {
            const struct hid_finger *finger = &report->fingers[i];
            if (!finger->id.width || !finger->tip.width || !finger->x.width || !finger->y.width)
                return false;
        }
        if (report->finger_count) {
            has_fingers = true;
            uint8_t limit = report->count.width ? report->contact_limit : report->finger_count;
            if (limit > layout->slots) layout->slots = limit;
        }
        /* Precision Touchpad buttons 1 and 2 are integrated and external
         * left respectively. Usage 3 is external right. */
        if (report->buttons[0].width || report->buttons[1].width) layout->buttons |= 1;
        if (report->buttons[2].width) layout->buttons |= 2;
    }
    struct hid_feature *features[] = {&layout->maximum, &layout->mode, &layout->button_type};
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i) {
        struct hid_feature *feature = features[i];
        if (!feature->field.width) continue;
        feature->bytes = (p->feature_bits[feature->id] + 7u) / 8u + (feature->id != 0);
        feature->preserve = p->feature_values[feature->id] > 1;
        if (feature->bytes > HID_I2C_PACKET_MAX - 2) return false;
    }
    return has_fingers;
}

bool hid_touch_parse(struct hid_touch_layout *layout, const uint8_t *data, size_t size)
{
    if (!layout || !data || !size || size > HID_I2C_REPORT_DESCRIPTOR_MAX)
        return false;
    *layout = (struct hid_touch_layout){0};
    struct hid_parser parser = {0};
    for (size_t at = 0; at < size;) {
        unsigned item = data[at++];
        if (item == 0xfe) {
            if (size - at < 2 || data[at] > size - at - 2) return false;
            at += data[at] + 2u;
            continue;
        }
        unsigned bytes = item & 3u;
        if (bytes == 3u) bytes = 4;
        if (bytes > size - at) return false;
        uint32_t value = 0;
        for (unsigned i = 0; i < bytes; ++i) value |= (uint32_t)data[at++] << (8u * i);
        unsigned tag = item >> 4;
        switch ((item >> 2) & 3u) {
        case GLOBAL:
            if (!parse_global(&parser, tag, value, bytes)) return false;
            break;
        case LOCAL:
            if (!parse_local(&parser, tag, value, bytes)) return false;
            break;
        case MAIN:
            if (tag == COLLECTION) {
                if (!start_collection(&parser, value)) return false;
            } else if (tag == END_COLLECTION) {
                if (!parser.depth) return false;
                --parser.depth;
            } else if (tag == INPUT || tag == FEATURE) {
                if (!parse_fields(&parser, layout, tag, value)) return false;
            }
            parser.local = (struct hid_locals){0};
            break;
        }
    }
    return finish_layout(&parser, layout);
}

uint32_t hid_touch_field(const struct hid_field *field, const uint8_t *data)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < field->width; ++i) {
        unsigned bit = field->bit + i;
        if (data[bit / 8u] & (1u << (bit % 8u))) value |= 1u << i;
    }
    return field->is_signed ? (uint32_t)signed_bits(value, field->width) : value;
}

bool hid_touch_feature_set(const struct hid_feature *feature, uint8_t *data, size_t size,
                            uint32_t value)
{
    unsigned prefix = feature->id != 0;
    const struct hid_field *field = &feature->field;
    if (!field->width || prefix >= size || size < feature->bytes ||
        field->bit + field->width > (size - prefix) * 8u ||
        (field->width < 32 && value >= (1u << field->width)))
        return false;
    if (prefix) *data++ = feature->id;
    for (unsigned i = 0; i < field->width; ++i) {
        unsigned bit = field->bit + i;
        uint8_t mask = 1u << (bit % 8u);
        if (value & (1u << i)) data[bit / 8u] |= mask;
        else data[bit / 8u] &= (uint8_t)~mask;
    }
    return true;
}

static uint8_t read_buttons(const struct hid_touch_report *report, const uint8_t *data,
                            uint8_t previous)
{
    if (report->buttons[0].width || report->buttons[1].width) {
        previous &= (uint8_t)~1u;
        if (hid_touch_field(&report->buttons[0], data) || hid_touch_field(&report->buttons[1], data))
            previous |= 1u;
    }
    if (report->buttons[2].width) {
        previous &= (uint8_t)~2u;
        if (hid_touch_field(&report->buttons[2], data)) previous |= 2u;
    }
    return previous;
}

static bool read_contact(const struct hid_touch_layout *layout, struct hid_touch_frame *frame,
                         const struct hid_finger *finger, const uint8_t *data)
{
    uint32_t id = hid_touch_field(&finger->id, data);
    for (unsigned i = 0; i < frame->received; ++i)
        if (frame->seen_ids[i] == id) return false;
    frame->seen_ids[frame->received++] = id;
    if (!hid_touch_field(&finger->tip, data)) return true;

    int32_t x = (int32_t)hid_touch_field(&finger->x, data);
    int32_t y = (int32_t)hid_touch_field(&finger->y, data);
    if (x < layout->x.minimum || x > layout->x.maximum ||
        y < layout->y.minimum || y > layout->y.maximum)
        return false;
    bool palm = finger->confidence.width && !hid_touch_field(&finger->confidence, data);
    frame->contacts[frame->count++] = (struct input_touchpad_contact){id, x, y, palm};
    return true;
}

enum hid_touch_result hid_touch_decode(const struct hid_touch_layout *layout,
                                       struct hid_touch_frame *frame,
                                       const uint8_t *data, size_t size, uint64_t now_ms)
{
    if (!size || !layout->report_count) return HID_TOUCH_INVALID;
    uint8_t id = layout->reports[0].id ? data[0] : 0;
    const struct hid_touch_report *report = NULL;
    for (unsigned i = 0; i < layout->report_count; ++i)
        if (layout->reports[i].id == id) { report = &layout->reports[i]; break; }
    if (!report) return HID_TOUCH_IGNORED; /* Mouse or vendor application. */
    if (size < report->bytes) return HID_TOUCH_INVALID;
    if (id) ++data;

    uint8_t buttons = read_buttons(report, data, frame->current_buttons);
    if (!report->finger_count) {
        frame->current_buttons = buttons;
        if (frame->expected) {
            frame->buttons = buttons;
            return HID_TOUCH_PARTIAL;
        }
        return HID_TOUCH_FRAME;
    }
    uint32_t stamp = hid_touch_field(&report->scan_time, data);
    uint32_t count = report->count.width ? hid_touch_field(&report->count, data) :
                                          report->finger_count;
    if (count > layout->slots) goto invalid;
    if (count || !frame->expected) {
        if (!count && report->scan_time.width && frame->last_scan_valid &&
            stamp == frame->last_scan_time && buttons != frame->current_buttons) {
            /* Precision Touchpad button-only packet using the last scan time. */
            frame->current_buttons = buttons;
            return HID_TOUCH_FRAME;
        }
        frame->expected = count;
        frame->received = frame->count = 0;
        frame->scan_time = stamp;
        frame->buttons = buttons;
        frame->expires = now_ms + HID_FRAME_MS;
    } else if (now_ms >= frame->expires ||
               (report->scan_time.width && frame->scan_time != stamp)) {
        goto invalid;
    }

    for (unsigned i = 0; i < report->finger_count && frame->received < frame->expected; ++i) {
        const struct hid_finger *finger = &report->fingers[i];
        /* Absent fields in an uncounted parallel report are padding. */
        if (!report->count.width && !hid_touch_field(&finger->tip, data)) {
            --frame->expected;
            continue;
        }
        if (!read_contact(layout, frame, finger, data)) goto invalid;
    }
    if (frame->received < frame->expected) return HID_TOUCH_PARTIAL;
    frame->expected = 0;
    frame->current_buttons = frame->buttons;
    frame->last_scan_valid = report->scan_time.width != 0;
    frame->last_scan_time = stamp;
    return HID_TOUCH_FRAME;

invalid:
    frame->expected = frame->received = frame->count = 0;
    frame->last_scan_valid = false;
    return HID_TOUCH_INVALID;
}
