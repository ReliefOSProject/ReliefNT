/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/array_size.h>
#include <linux/usb/ch9.h>
#include <linux/export.h>

const char *usb_speed_string(enum usb_device_speed speed)
{
    static const char *const names[] = {
        "UNKNOWN", "low-speed", "full-speed", "high-speed", "wireless",
        "super-speed", "super-speed-plus",
    };
    return names[(unsigned int)speed < ARRAY_SIZE(names) ? (unsigned int)speed : 0];
}
EXPORT_SYMBOL_GPL(usb_speed_string);

const char *usb_state_string(enum usb_device_state state)
{
    static const char *const names[] = {
        "not attached", "attached", "powered", "reconnecting", "unauthenticated",
        "default", "addressed", "configured", "suspended",
    };
    return (unsigned int)state < ARRAY_SIZE(names) ? names[state] : "UNKNOWN";
}
EXPORT_SYMBOL_GPL(usb_state_string);
