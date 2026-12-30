/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_USB_HUB_H
#define __LINUX_USB_HUB_H
#include <linux/usb/ch9.h>
#include <uapi/linux/usb/ch11.h>

/** @brief Decode an enabled USB 2.0 hub's wPortStatus (Table 11-21).
 * Bit 8 is port power. Only bits 9 and 10 encode downstream speed.
 * This does not apply to host root registers or SuperSpeed hubs.
 * @return False for reserved flags or an impossible upstream speed.
 */
static inline bool usb2_hub_port_speed(uint16_t status, uint8_t upstream, uint8_t *speed)
{
    if (upstream != USB_SPEED_FULL && upstream != USB_SPEED_HIGH) return false;
    switch (status & 0x0600u) {
    case 0:       *speed = USB_SPEED_FULL; return true;
    case 0x0200u: *speed = USB_SPEED_LOW; return true;
    case 0x0400u:
        if (upstream != USB_SPEED_HIGH) return false;
        *speed = USB_SPEED_HIGH;
        return true;
    default: return false;
    }
}

#endif
