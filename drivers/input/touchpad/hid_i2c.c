/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <reliefnt/heap.h>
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

static int hid_read_register(struct hid_i2c *hid, uint16_t reg, uint8_t *buffer, size_t bytes)
{
    uint8_t address[2];
    put_le16(address, reg);
    return dw_i2c_transfer(hid->bus, address, sizeof(address), buffer, bytes);
}

int hid_i2c_descriptor(struct hid_i2c *hid, struct dw_i2c *bus, uint16_t reg)
{
    uint8_t descriptor[HID_I2C_DESCRIPTOR_SIZE];
    hid->bus = bus;
    int rc = hid_read_register(hid, reg, descriptor, sizeof(descriptor));
    if (rc) return rc;
    if (get_le16(descriptor) != sizeof(descriptor) ||
        get_le16(descriptor + 2) != HID_I2C_VERSION)
        return -EPROTO;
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
        hid->command_register == hid->descriptor_register)
        return -EPROTO;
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
    return dw_i2c_transfer(hid->bus, command, length, NULL, 0);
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

static int hid_get_feature(struct hid_i2c *hid, const struct hid_feature *feature)
{
    uint8_t command[7];
    size_t length = hid_encode_command(hid, command, HID_GET_REPORT,
                                       HID_I2C_FEATURE_REPORT, feature->id);
    put_le16(command + length, hid->data_register);
    int rc = dw_i2c_transfer(hid->bus, command, length + 2, hid->packet, feature->bytes + 2);
    if (rc) return rc;
    if (get_le16(hid->packet) != feature->bytes + 2 ||
        (feature->id && hid->packet[2] != feature->id))
        return -EPROTO;
    return 0;
}

int hid_i2c_set_touchpad_mode(struct hid_i2c *hid)
{
    const struct hid_feature *mode = &hid->layout.mode;
    if (!mode->field.width) return 0;
    if (mode->preserve) {
        int rc = hid_get_feature(hid, mode);
        if (rc) return rc;
    } else {
        __builtin_memset(hid->packet, 0, mode->bytes + 2);
    }
    if (!hid_touch_feature_set(mode, hid->packet + 2, mode->bytes, 3))
        return -EPROTO;

    uint8_t command[HID_I2C_PACKET_MAX + 7];
    size_t length = hid_encode_command(hid, command, HID_SET_REPORT,
                                       HID_I2C_FEATURE_REPORT, mode->id);
    put_le16(command + length, hid->data_register);
    length += 2;
    put_le16(hid->packet, mode->bytes + 2);
    __builtin_memcpy(command + length, hid->packet, mode->bytes + 2);
    return dw_i2c_transfer(hid->bus, command, length + mode->bytes + 2, NULL, 0);
}

int hid_i2c_setup(struct hid_i2c *hid)
{
    uint8_t *descriptor = kernel_malloc(hid->descriptor_size);
    if (!descriptor) return -ENOMEM;
    int rc = hid_read_register(hid, hid->descriptor_register, descriptor, hid->descriptor_size);
    if (!rc && !hid_touch_parse(&hid->layout, descriptor, hid->descriptor_size))
        rc = -EPROTO;
    kernel_free(descriptor);
    if (rc) return rc;
    for (unsigned i = 0; i < hid->layout.report_count; ++i)
        if (hid->layout.reports[i].bytes + 2 > hid->input_size)
            return -EPROTO;

    const struct hid_feature *max = &hid->layout.maximum;
    if (max->field.width) {
        rc = hid_get_feature(hid, max);
        if (rc) return rc;
        uint32_t slots = hid_touch_field(&max->field, hid->packet + 2 + (max->id != 0));
        if (!slots || slots > INPUT_TOUCHPAD_SLOTS || slots > hid->layout.slots)
            return -EPROTO;
        hid->layout.slots = slots;
    }
    hid->buttonpad = hid->layout.buttons == 1;
    const struct hid_feature *button = &hid->layout.button_type;
    if (button->field.width) {
        rc = hid_get_feature(hid, button);
        if (rc) return rc;
        hid->buttonpad = hid_touch_field(&button->field, hid->packet + 2 + (button->id != 0)) == 0;
    }
    return hid_i2c_set_touchpad_mode(hid);
}
