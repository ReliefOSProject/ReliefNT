/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_USB_HID_H
#define RELIEFNT_USB_HID_H
#include <reliefnt/types.h>

#define USB_HID_MOUSE_REPORTS 4u
#define USB_HID_MAX_REPORT_DESCRIPTOR 512u

struct usb_hid_mouse_field {
    uint16_t offset;
    uint8_t bits;
    bool signed_value;
};
struct usb_hid_mouse_layout {
    uint8_t id;
    uint16_t bytes;
    struct usb_hid_mouse_field x, y, wheel, buttons[3];
};

struct usb_hid_state {
    uint8_t modifier, keys[6], buttons;
    int32_t x, y;
    uint8_t mouse_layout_count;
    bool has_report_ids;
    struct usb_hid_mouse_layout mouse[USB_HID_MOUSE_REPORTS];
};

/** @brief Translate one complete HID boot keyboard report, ignoring rollover.
 * @param state Per-interface held-key state, exclusively owned by the poller.
 * @param report Borrowed boot report. @param length Actual readable byte count.
 * IRQ/task context; emits physical input without allocation or blocking.
 */
void usb_hid_boot_keyboard(struct usb_hid_state *state, const uint8_t *report,
                           uint32_t length);
/** @brief Deliver USB-relative mouse input using a parsed report layout or boot format.
 * @param state Per-interface pointer state. @param report Borrowed interrupt report.
 * @param length Actual readable byte count. IRQ/task context, bounded input only.
 */
void usb_hid_mouse(struct usb_hid_state *state, const uint8_t *report,
                        uint32_t length);
/** @brief Decode the mouse Input item layout before arming interrupt transfers.
 * @param state Per-interface state, unchanged on failure.
 * @param descriptor Borrowed HID report descriptor. @param length Descriptor size.
 * @param packet_size Maximum interrupt report size admitted by the host.
 * @return True when a relative pointer report was found and fits the endpoint.
 */
bool usb_hid_mouse_parse(struct usb_hid_state *state, const uint8_t *descriptor,
                         uint32_t length, uint16_t packet_size);
/** @brief Read the report descriptor size from a HID class descriptor. */
uint16_t usb_hid_report_size(const uint8_t *descriptor, uint8_t length);

/** @brief Release all held keys/buttons before an interface is disconnected.
 * @param state Exclusive retained interface state. IRQ/task context; no wait.
 */
void usb_hid_boot_release(struct usb_hid_state *state);
#endif
