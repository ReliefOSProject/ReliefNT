/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/errno.h>
#include <reliefnt/console.h>
#include <reliefnt/time.h>
#include "../../drivers/input/touchpad/internal.h"

#define FINGER_DESCRIPTOR \
    0x05,0x0d, 0x09,0x22, 0xa1,0x02, 0xa4, \
    0x09,0x42, 0x09,0x47, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x02, 0x81,0x02, \
    0x95,0x06, 0x81,0x03, \
    0x09,0x51, 0x25,0x0f, 0x75,0x08, 0x95,0x01, 0x81,0x02, \
    0x05,0x01, 0x09,0x30, 0x26,0xff,0x0f, 0x35,0x00, 0x46,0x4c,0x04, \
    0x55,0x0e, 0x65,0x11, 0x75,0x10, 0x81,0x02, \
    0x09,0x31, 0x46,0x58,0x02, 0x81,0x02, 0xb4, 0xc0

/* Two contacts per report, four contacts per hybrid frame. The non-touchpad
 * application and the feature Report IDs exercise separate HID bit offsets. */
static const uint8_t descriptor[] = {
    0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x85,0x01,
    0x09,0x30, 0x75,0x08, 0x95,0x01, 0x81,0x06, 0xc0,
    0x05,0x0d, 0x09,0x05, 0xa1,0x01, 0x85,0x05,
    FINGER_DESCRIPTOR, FINGER_DESCRIPTOR,
    0x09,0x54, 0x15,0x00, 0x25,0x04, 0x75,0x08, 0x95,0x01, 0x81,0x02,
    0x09,0x56, 0x26,0xff,0x7f, 0x75,0x10, 0x81,0x02,
    0x05,0x09, 0x19,0x01, 0x29,0x01, 0x25,0x01, 0x75,0x01, 0x81,0x02,
    0x75,0x07, 0x81,0x03,
    0x05,0x0d, 0x85,0x13, 0x09,0x55, 0x09,0x59, 0x25,0x04,
    0x75,0x08, 0x95,0x02, 0xb1,0x02, 0xc0,
    0x09,0x0e, 0xa1,0x01, 0x85,0x21, 0x09,0x52, 0x09,0x53, 0x25,0x0f,
    0x75,0x04, 0x95,0x02, 0xb1,0x02, 0xc0,
};

static const uint8_t hid_descriptor[30] = {
    30,0, 0,1, sizeof(descriptor) & 0xff, sizeof(descriptor) >> 8, 0x22,0,
    0x23,0, 19,0, 0,0, 0,0, 0x24,0, 0x25,0, 0xcb,0x06, 0x92,0x7e, 0x01,0,
};

void *kernel_malloc(size_t bytes) { return malloc(bytes); }
void kernel_free(void *value) { free(value); }

static unsigned transfer_index;
static unsigned failed_transfer = UINT32_MAX;
static unsigned warnings;
static char logs[8192];

uint64_t time_uptime_us(void)
{
    static uint64_t now;
    now += 100;
    return now;
}

void console_log(enum console_log_level level, const char *format, ...)
{
    size_t used = strlen(logs);
    va_list args;
    va_start(args, format);
    int count = vsnprintf(logs + used, sizeof(logs) - used, format, args);
    va_end(args);
    assert(count >= 0 && (size_t)count < sizeof(logs) - used);
    if (level == CONSOLE_LOG_WARN) ++warnings;
}

int dw_i2c_transfer(struct dw_i2c *bus, const uint8_t *out, size_t out_size,
                     uint8_t *in, size_t in_size)
{
    const uint8_t read_descriptor[] = {0x20,0};
    const uint8_t power[] = {0x24,0, 0,8};
    const uint8_t reset[] = {0x24,0, 0,1};
    const uint8_t read_report[] = {0x22,0};
    const uint8_t get_caps[] = {0x24,0, 0x3f,2,0x13, 0x25,0};
    const uint8_t get_mode[] = {0x24,0, 0x3f,2,0x21, 0x25,0};
    const uint8_t set_mode[] = {0x24,0, 0x3f,3,0x21, 0x25,0, 4,0,0x21,0xa3};
    const uint8_t caps[] = {5,0, 0x13,4,0};
    const uint8_t mode[] = {4,0, 0x21,0xa0};
    const uint8_t reset_ack[19] = {0};
    const uint8_t bad_length[19] = {20,0};
    const struct transfer {
        const uint8_t *out, *in;
        size_t out_size, in_size;
    } transfers[] = {
        {read_descriptor, hid_descriptor, sizeof(read_descriptor), sizeof(hid_descriptor)},
        {power, NULL, sizeof(power), 0},
        {reset, NULL, sizeof(reset), 0},
        {NULL, reset_ack, 0, sizeof(reset_ack)},
        {read_report, descriptor, sizeof(read_report), sizeof(descriptor)},
        {get_caps, caps, sizeof(get_caps), sizeof(caps)},
        {get_caps, caps, sizeof(get_caps), sizeof(caps)},
        {get_mode, mode, sizeof(get_mode), sizeof(mode)},
        {set_mode, NULL, sizeof(set_mode), 0},
        {NULL, bad_length, 0, sizeof(bad_length)},
    };
    assert(bus->address == 0x2c);
    assert(transfer_index < sizeof(transfers) / sizeof(transfers[0]));
    const struct transfer *expected = &transfers[transfer_index++];
    assert(out_size == expected->out_size && in_size == expected->in_size);
    if (out_size) assert(out && memcmp(out, expected->out, out_size) == 0);
    else assert(!out);
    if (transfer_index - 1 == failed_transfer) return -ETIMEDOUT;
    if (in_size) {
        assert(in);
        memcpy(in, expected->in, in_size);
    }
    return 0;
}

static void check_setup_diagnostics(const struct hid_i2c *configured)
{
    const struct {
        unsigned transfer;
        const char *message;
    } cases[] = {
        {4, "read=report-descriptor reg=0x0022"},
        {5, "GET_REPORT feature=contact-max report_id=0x13"},
        {6, "GET_REPORT feature=button-type report_id=0x13"},
        {7, "GET_REPORT feature=input-mode report_id=0x21"},
        {8, "SET_REPORT feature=input-mode report_id=0x21"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct hid_i2c hid = *configured;
        transfer_index = 4;
        failed_transfer = cases[i].transfer;
        warnings = 0;
        logs[0] = 0;
        assert(hid_i2c_setup(&hid) == -ETIMEDOUT);
        assert(transfer_index == failed_transfer + 1);
        assert(warnings == 1);
        assert(strstr(logs, cases[i].message));
        assert(strstr(logs, "addr=0x2c"));
        assert(strstr(logs, "rc=-110 elapsed_us=100"));
    }
    failed_transfer = UINT32_MAX;
}

static void check_frames(const struct hid_touch_layout *layout)
{
    struct hid_touch_frame frame = {0};
    uint8_t first[] = {5, 3,7,1,0,2,0, 1,3,3,0,4,0, 3,17,0,1};
    uint8_t second[] = {5, 3,6,5,0,6,0, 0,0,0,0,0,0, 0,17,0,0};
    uint8_t release[] = {5, 0,0,0,0,0,0, 0,0,0,0,0,0, 0,18,0,0};
    const uint8_t mouse[] = {1, 0};
    assert(hid_touch_decode(layout, &frame, mouse, sizeof(mouse), 3) == HID_TOUCH_IGNORED);
    assert(hid_touch_decode(layout, &frame, first, 2, 4) == HID_TOUCH_INVALID);
    assert(hid_touch_decode(layout, &frame, first, sizeof(first), 10) == HID_TOUCH_PARTIAL);
    assert(hid_touch_decode(layout, &frame, second, sizeof(second), 19) == HID_TOUCH_FRAME);
    assert(frame.count == 3 && frame.current_buttons == 1);
    assert(frame.contacts[0].id == 7 && frame.contacts[0].x == 1 && frame.contacts[0].y == 2);
    assert(frame.contacts[1].id == 3 && frame.contacts[1].palm);
    assert(frame.contacts[2].id == 6 && !frame.contacts[2].palm);

    second[16] = 0;
    assert(hid_touch_decode(layout, &frame, second, sizeof(second), 24) == HID_TOUCH_FRAME);
    assert(frame.count == 3 && frame.current_buttons == 0);
    assert(hid_touch_decode(layout, &frame, release, sizeof(release), 29) == HID_TOUCH_FRAME);
    assert(frame.count == 0 && frame.current_buttons == 0);

    first[13] = 2;
    first[7] = 0; /* Tip-up entry still counts on the wire. */
    assert(hid_touch_decode(layout, &frame, first, sizeof(first), 32) == HID_TOUCH_FRAME);
    assert(frame.count == 1 && frame.contacts[0].id == 7);

    first[13] = 3;
    assert(hid_touch_decode(layout, &frame, first, sizeof(first), 40) == HID_TOUCH_PARTIAL);
    second[2] = 7; /* Duplicate contact ID across two parts. */
    assert(hid_touch_decode(layout, &frame, second, sizeof(second), 41) == HID_TOUCH_INVALID);
    assert(!frame.expected && !frame.count);

    assert(hid_touch_decode(layout, &frame, first, sizeof(first), 50) == HID_TOUCH_PARTIAL);
    second[2] = 6;
    assert(hid_touch_decode(layout, &frame, second, sizeof(second), 151) == HID_TOUCH_INVALID);
    assert(hid_touch_decode(layout, &frame, first, sizeof(first), 155) == HID_TOUCH_PARTIAL);
    second[14] = 19;
    assert(hid_touch_decode(layout, &frame, second, sizeof(second), 156) == HID_TOUCH_INVALID);
    first[4] = 0x10; /* Out-of-range active coordinate. */
    assert(hid_touch_decode(layout, &frame, first, sizeof(first), 157) == HID_TOUCH_INVALID);
    first[13] = 5;
    assert(hid_touch_decode(layout, &frame, first, sizeof(first), 166) == HID_TOUCH_INVALID);
}

int main(void)
{
    struct dw_i2c bus = {.address = 0x2c};
    struct hid_i2c hid = {0};
    assert(hid_i2c_descriptor(&hid, &bus, 0x20) == 0);
    assert(hid.vendor == 0x06cb && hid.product == 0x7e92 && hid.input_size == 19);
    assert(hid_i2c_power(&hid, true) == 0);
    assert(hid_i2c_reset(&hid) == 0 && hid_i2c_read_input(&hid) == 0);
    assert(hid_i2c_setup(&hid) == 0 && hid_i2c_read_input(&hid) == -EPROTO);
    assert(transfer_index == 10);
    assert(hid.layout.x.maximum == 4095 && hid.layout.x.resolution == 37);
    assert(hid.layout.y.maximum == 4095 && hid.layout.y.resolution == 68);
    assert(hid.layout.slots == 4 && hid.layout.buttons == 1 && hid.buttonpad && hid.layout.confidence);
    assert(warnings == 0);
    assert(strstr(logs, "read=report-descriptor"));
    assert(strstr(logs, "GET_REPORT feature=contact-max"));
    assert(strstr(logs, "GET_REPORT feature=button-type"));
    assert(strstr(logs, "GET_REPORT feature=input-mode"));
    assert(strstr(logs, "SET_REPORT feature=input-mode"));
    check_setup_diagnostics(&hid);
    check_frames(&hid.layout);
    assert(hid_i2c_input_length((const uint8_t[]){2,0}, 2) == -EPROTO);
    assert(!hid_touch_parse(&hid.layout, descriptor, sizeof(descriptor) - 1));
    assert(!hid_touch_parse(&hid.layout, (const uint8_t[]){0xfe,3,0,0}, 4));
    assert(!hid_touch_parse(&hid.layout, (const uint8_t[]){0xb4}, 1));
    for (size_t size = 0; size < sizeof(descriptor); ++size)
        (void)hid_touch_parse(&hid.layout, descriptor, size);
    puts("PASS HID-over-I2C framing, extended feature IDs, parallel/hybrid touchpad reports and invalid input");
    return 0;
}
