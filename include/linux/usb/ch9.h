/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_USB_CH9_H
#define _LINUX_USB_CH9_H
#include <linux/types.h>
#include <linux/byteorder/generic.h>
#include <uapi/linux/usb/ch9.h>

const char *usb_speed_string(enum usb_device_speed speed);
const char *usb_state_string(enum usb_device_state state);
#endif
