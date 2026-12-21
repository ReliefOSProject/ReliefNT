/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_I2C_TOUCHPAD_INTERNAL_H
#define RELIEFNT_I2C_TOUCHPAD_INTERNAL_H

#include <reliefnt/input.h>

#define HID_I2C_DESCRIPTOR_SIZE 30u
#define HID_I2C_REPORT_DESCRIPTOR_MAX 4096u
#define HID_I2C_PACKET_MAX 512u
#define HID_TOUCHPAD_REPORTS 4u

struct dw_i2c {
    volatile uint32_t *regs;
    uint32_t speed;
    uint16_t address, tx_depth, rx_depth;
};

int dw_i2c_init(struct dw_i2c *bus, void *registers, uint64_t base,
                 uint16_t address, uint32_t speed);
void dw_i2c_stop(struct dw_i2c *bus);
int dw_i2c_transfer(struct dw_i2c *bus, const uint8_t *write, size_t write_len,
                     uint8_t *read, size_t read_len);

struct cnl_gpio_irq {
    volatile uint32_t *regs;
    uint64_t base;
    uint32_t mask, enable, status, padcfg, saved_cfg, saved_enable;
    bool direct_mapping;
};

bool cnl_gpio_init(struct cnl_gpio_irq *gpio, const uint64_t communities[4],
                    uint16_t pin, bool active_low);
bool cnl_gpio_pending(const struct cnl_gpio_irq *gpio);
void cnl_gpio_enable(struct cnl_gpio_irq *gpio, bool enable);
void cnl_gpio_stop(struct cnl_gpio_irq *gpio);

struct hid_field {
    uint16_t bit;
    uint8_t width;
    bool is_signed;
};

struct hid_finger {
    struct hid_field id, tip, confidence, x, y;
    uint16_t collection;
};

struct hid_touch_report {
    struct hid_finger fingers[INPUT_TOUCHPAD_SLOTS];
    struct hid_field count, scan_time, buttons[3];
    uint16_t bytes;
    uint8_t id, finger_count, contact_limit;
};

struct hid_feature {
    struct hid_field field;
    uint16_t bytes;
    uint8_t id;
    bool preserve;
};

struct hid_touch_layout {
    struct hid_touch_report reports[HID_TOUCHPAD_REPORTS];
    struct hid_feature maximum, mode, button_type;
    struct input_absinfo x, y;
    uint8_t report_count, slots, buttons;
    bool confidence;
};

struct hid_touch_frame {
    struct input_touchpad_contact contacts[INPUT_TOUCHPAD_SLOTS];
    uint64_t expires;
    uint32_t seen_ids[INPUT_TOUCHPAD_SLOTS], scan_time;
    uint8_t count, expected, received, buttons;
    uint8_t current_buttons, last_scan_valid;
    uint32_t last_scan_time;
};

enum hid_touch_result {
    HID_TOUCH_INVALID = -1,
    HID_TOUCH_IGNORED,
    HID_TOUCH_PARTIAL,
    HID_TOUCH_FRAME,
};

bool hid_touch_parse(struct hid_touch_layout *layout, const uint8_t *data, size_t size);
uint32_t hid_touch_field(const struct hid_field *field, const uint8_t *data);
bool hid_touch_feature_set(const struct hid_feature *feature, uint8_t *data, size_t size,
                            uint32_t value);
enum hid_touch_result hid_touch_decode(const struct hid_touch_layout *layout,
                                       struct hid_touch_frame *frame,
                                       const uint8_t *data, size_t size, uint64_t now_ms);

struct hid_i2c {
    struct dw_i2c *bus;
    struct hid_touch_layout layout;
    struct hid_touch_frame frame;
    uint16_t input_size, descriptor_register, descriptor_size;
    uint16_t command_register, data_register;
    uint16_t vendor, product, version;
    bool buttonpad;
    uint8_t packet[HID_I2C_PACKET_MAX];
};

int hid_i2c_descriptor(struct hid_i2c *hid, struct dw_i2c *bus, uint16_t reg);
int hid_i2c_power(struct hid_i2c *hid, bool on);
int hid_i2c_reset(struct hid_i2c *hid);
int hid_i2c_setup(struct hid_i2c *hid);
int hid_i2c_set_touchpad_mode(struct hid_i2c *hid);
/* Return zero for RESET complete, the positive payload size, or errno. */
int hid_i2c_read_input(struct hid_i2c *hid);
int hid_i2c_input_length(const uint8_t *packet, size_t bytes);

#endif
