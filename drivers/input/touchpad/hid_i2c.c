/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <reliefnt/time.h>
#include "internal.h"

enum hid_i2c_opcode { HID_RESET = 1, HID_GET_REPORT, HID_SET_REPORT, HID_SET_POWER = 8 };
#define HID_I2C_FEATURE_REPORT 3u
#define HID_I2C_VERSION 0x0100u
#define HID_I2C_POWER_ON 0u
#define HID_I2C_POWER_SLEEP 1u

static uint16_t get_le16(const uint8_t *bytes)
{
    return bytes[0] | (uint16_t)bytes[1] << 8;
}

static void put_le16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = value;
    bytes[1] = value >> 8;
}

static int hid_read_register(struct hid_i2c *hid, uint16_t reg, uint8_t *buffer,
                              size_t bytes, const char *purpose)
{
    uint8_t address[2];
    put_le16(address, reg);
    uint64_t started = time_uptime_us();
    int rc = dw_i2c_transfer(hid->bus, address, sizeof(address), buffer, bytes);
    uint64_t elapsed = time_uptime_us() - started;
    console_log(rc ? CONSOLE_LOG_WARN : CONSOLE_LOG_DEBUG,
                "[i2c-hid] addr=0x%02x read=%s reg=0x%04x bytes=%u rc=%d elapsed_us=%llu\n",
                (unsigned)hid->bus->address, purpose, (unsigned)reg, (unsigned)bytes,
                rc, (unsigned long long)elapsed);
    return rc;
}

int hid_i2c_descriptor(struct hid_i2c *hid, struct dw_i2c *bus, uint16_t reg)
{
    uint8_t descriptor[HID_I2C_DESCRIPTOR_SIZE];
    hid->bus = bus;
    int rc = hid_read_register(hid, reg, descriptor, sizeof(descriptor), "HID-descriptor");
    if (rc) return rc;
    if (get_le16(descriptor) != sizeof(descriptor) ||
        get_le16(descriptor + 2) != HID_I2C_VERSION) {
        console_warn("[i2c-hid] addr=0x%02x invalid HID descriptor length=%u version=0x%04x rc=%d\n",
                     (unsigned)bus->address, (unsigned)get_le16(descriptor),
                     (unsigned)get_le16(descriptor + 2), -EPROTO);
        return -EPROTO;
    }
    hid->descriptor_size = get_le16(descriptor + 4);
    hid->descriptor_register = get_le16(descriptor + 6);
    hid->input_size = get_le16(descriptor + 10);
    hid->command_register = get_le16(descriptor + 16);
    hid->data_register = get_le16(descriptor + 18);
    hid->vendor = get_le16(descriptor + 20);
    hid->product = get_le16(descriptor + 22);
    hid->version = get_le16(descriptor + 24);
    if (!hid->descriptor_size || hid->descriptor_size > HID_I2C_REPORT_DESCRIPTOR_MAX ||
        hid->input_size < 3 || hid->input_size > HID_I2C_PACKET_MAX ||
        !hid->vendor || !hid->product ||
        hid->command_register == hid->data_register ||
        hid->command_register == hid->descriptor_register) {
        console_warn("[i2c-hid] addr=0x%02x invalid HID descriptor fields rc=%d\n",
                     (unsigned)bus->address, -EPROTO);
        return -EPROTO;
    }
    console_debug("[i2c-hid] addr=0x%02x HID %04x:%04x version=0x%04x report_reg=0x%04x report_bytes=%u input_bytes=%u command_reg=0x%04x data_reg=0x%04x\n",
                  (unsigned)bus->address, (unsigned)hid->vendor, (unsigned)hid->product,
                  (unsigned)hid->version, (unsigned)hid->descriptor_register,
                  (unsigned)hid->descriptor_size, (unsigned)hid->input_size,
                  (unsigned)hid->command_register, (unsigned)hid->data_register);
    return 0;
}

static size_t hid_encode_command(struct hid_i2c *hid, uint8_t *bytes,
                                 enum hid_i2c_opcode opcode, uint8_t type, uint8_t id)
{
    put_le16(bytes, hid->command_register);
    bytes[2] = (type << 4) | (id < 15 ? id : 15);
    bytes[3] = opcode;
    if (id < 15) return 4;
    bytes[4] = id;
    return 5;
}

static int hid_command(struct hid_i2c *hid, enum hid_i2c_opcode opcode, uint8_t param)
{
    uint8_t command[5];
    size_t length = hid_encode_command(hid, command, opcode, 0, param);
    uint64_t started = time_uptime_us();
    int rc = dw_i2c_transfer(hid->bus, command, length, NULL, 0);
    uint64_t elapsed = time_uptime_us() - started;
    console_log(rc ? CONSOLE_LOG_WARN : CONSOLE_LOG_DEBUG,
                "[i2c-hid] addr=0x%02x opcode=0x%02x param=%u rc=%d elapsed_us=%llu\n",
                (unsigned)hid->bus->address, (unsigned)opcode, (unsigned)param,
                rc, (unsigned long long)elapsed);
    return rc;
}

int hid_i2c_power(struct hid_i2c *hid, bool on)
{
    return hid_command(hid, HID_SET_POWER, on ? HID_I2C_POWER_ON : HID_I2C_POWER_SLEEP);
}

int hid_i2c_reset(struct hid_i2c *hid)
{
    return hid_command(hid, HID_RESET, 0);
}

int hid_i2c_input_length(const uint8_t *packet, size_t size)
{
    if (size < sizeof(uint16_t)) return -EPROTO;
    uint16_t bytes = get_le16(packet);
    if (!bytes) return 0;
    if (bytes <= 2 || bytes > size) return -EPROTO;
    return bytes - 2;
}

int hid_i2c_read_input(struct hid_i2c *hid)
{
    /* The device selects its Input register on an interrupt-driven bare
     * read. Read the advertised maximum and use the packet's length prefix. */
    int rc = dw_i2c_transfer(hid->bus, NULL, 0, hid->packet, hid->input_size);
    return rc ? rc : hid_i2c_input_length(hid->packet, hid->input_size);
}

static int hid_get_feature(struct hid_i2c *hid, const struct hid_feature *feature,
                            const char *purpose)
{
    uint8_t command[7];
    size_t length = hid_encode_command(hid, command, HID_GET_REPORT,
                                       HID_I2C_FEATURE_REPORT, feature->id);
    put_le16(command + length, hid->data_register);
    uint64_t started = time_uptime_us();
    int rc = dw_i2c_transfer(hid->bus, command, length + 2, hid->packet, feature->bytes + 2);
    uint64_t elapsed = time_uptime_us() - started;
    if (!rc && (get_le16(hid->packet) != feature->bytes + 2 ||
                (feature->id && hid->packet[2] != feature->id))) {
        console_warn("[i2c-hid] addr=0x%02x invalid Feature reply expected_bytes=%u actual_bytes=%u expected_id=0x%02x actual_id=0x%02x\n",
                     (unsigned)hid->bus->address, (unsigned)feature->bytes + 2,
                     (unsigned)get_le16(hid->packet), (unsigned)feature->id,
                     feature->id ? (unsigned)hid->packet[2] : 0u);
        rc = -EPROTO;
    }
    console_log(rc ? CONSOLE_LOG_WARN : CONSOLE_LOG_DEBUG,
                "[i2c-hid] addr=0x%02x GET_REPORT feature=%s report_id=0x%02x bytes=%u rc=%d elapsed_us=%llu\n",
                (unsigned)hid->bus->address, purpose, (unsigned)feature->id,
                (unsigned)feature->bytes + 2, rc, (unsigned long long)elapsed);
    return rc;
}

int hid_i2c_set_touchpad_mode(struct hid_i2c *hid)
{
    const struct hid_feature *mode = &hid->layout.mode;
    if (!mode->field.width) {
        console_debug("[i2c-hid] addr=0x%02x input-mode Feature absent\n",
                      (unsigned)hid->bus->address);
        return 0;
    }
    if (mode->preserve) {
        int rc = hid_get_feature(hid, mode, "input-mode");
        if (rc) return rc;
    } else {
        __builtin_memset(hid->packet, 0, mode->bytes + 2);
    }
    if (!hid_touch_feature_set(mode, hid->packet + 2, mode->bytes, 3)) {
        console_warn("[i2c-hid] addr=0x%02x encode input-mode report_id=0x%02x bytes=%u rc=%d\n",
                     (unsigned)hid->bus->address, (unsigned)mode->id,
                     (unsigned)mode->bytes, -EPROTO);
        return -EPROTO;
    }

    uint8_t command[HID_I2C_PACKET_MAX + 7];
    size_t length = hid_encode_command(hid, command, HID_SET_REPORT,
                                       HID_I2C_FEATURE_REPORT, mode->id);
    put_le16(command + length, hid->data_register);
    length += 2;
    put_le16(hid->packet, mode->bytes + 2);
    __builtin_memcpy(command + length, hid->packet, mode->bytes + 2);
    uint64_t started = time_uptime_us();
    int rc = dw_i2c_transfer(hid->bus, command, length + mode->bytes + 2, NULL, 0);
    uint64_t elapsed = time_uptime_us() - started;
    console_log(rc ? CONSOLE_LOG_WARN : CONSOLE_LOG_DEBUG,
                "[i2c-hid] addr=0x%02x SET_REPORT feature=input-mode report_id=0x%02x mode=3 bytes=%u rc=%d elapsed_us=%llu\n",
                (unsigned)hid->bus->address, (unsigned)mode->id,
                (unsigned)mode->bytes + 2, rc, (unsigned long long)elapsed);
    return rc;
}

int hid_i2c_setup(struct hid_i2c *hid)
{
    uint8_t *descriptor = kernel_malloc(hid->descriptor_size);
    if (!descriptor) {
        console_warn("[i2c-hid] addr=0x%02x allocate report descriptor bytes=%u rc=%d\n",
                     (unsigned)hid->bus->address, (unsigned)hid->descriptor_size, -ENOMEM);
        return -ENOMEM;
    }
    int rc = hid_read_register(hid, hid->descriptor_register, descriptor,
                               hid->descriptor_size, "report-descriptor");
    if (!rc && !hid_touch_parse(&hid->layout, descriptor, hid->descriptor_size)) {
        console_warn("[i2c-hid] addr=0x%02x parse report descriptor bytes=%u rc=%d\n",
                     (unsigned)hid->bus->address, (unsigned)hid->descriptor_size, -EPROTO);
        rc = -EPROTO;
    }
    kernel_free(descriptor);
    if (rc) return rc;
    for (unsigned i = 0; i < hid->layout.report_count; ++i)
        if (hid->layout.reports[i].bytes + 2 > hid->input_size) {
            console_warn("[i2c-hid] addr=0x%02x oversized input report_id=0x%02x bytes=%u input_bytes=%u rc=%d\n",
                         (unsigned)hid->bus->address, (unsigned)hid->layout.reports[i].id,
                         (unsigned)hid->layout.reports[i].bytes + 2,
                         (unsigned)hid->input_size, -EPROTO);
            return -EPROTO;
        }
    console_debug("[i2c-hid] addr=0x%02x report descriptor parsed reports=%u slots=%u buttons=%u\n",
                  (unsigned)hid->bus->address, (unsigned)hid->layout.report_count,
                  (unsigned)hid->layout.slots, (unsigned)hid->layout.buttons);

    const struct hid_feature *max = &hid->layout.maximum;
    if (max->field.width) {
        rc = hid_get_feature(hid, max, "contact-max");
        if (rc) return rc;
        uint32_t slots = hid_touch_field(&max->field, hid->packet + 2 + (max->id != 0));
        if (!slots || slots > INPUT_TOUCHPAD_SLOTS || slots > hid->layout.slots) {
            console_warn("[i2c-hid] addr=0x%02x invalid contact-max slots=%u descriptor_slots=%u rc=%d\n",
                         (unsigned)hid->bus->address, slots, (unsigned)hid->layout.slots, -EPROTO);
            return -EPROTO;
        }
        hid->layout.slots = slots;
        console_debug("[i2c-hid] addr=0x%02x contact-max slots=%u\n",
                      (unsigned)hid->bus->address, slots);
    }
    hid->buttonpad = hid->layout.buttons == 1;
    const struct hid_feature *button = &hid->layout.button_type;
    if (button->field.width) {
        rc = hid_get_feature(hid, button, "button-type");
        if (rc) return rc;
        hid->buttonpad = hid_touch_field(&button->field, hid->packet + 2 + (button->id != 0)) == 0;
        console_debug("[i2c-hid] addr=0x%02x button-type buttonpad=%u\n",
                      (unsigned)hid->bus->address, (unsigned)hid->buttonpad);
    }
    return hid_i2c_set_touchpad_mode(hid);
}
