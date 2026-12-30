/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_USB_INPUT_H
#define _LINUX_USB_INPUT_H
#include <linux/input.h>
#include <linux/usb.h>
static inline void usb_to_input_id(const struct usb_device *dev, struct input_id *id)
{
    *id = (struct input_id) {
        .bustype = BUS_USB, .vendor = le16_to_cpu(dev->descriptor.idVendor),
        .product = le16_to_cpu(dev->descriptor.idProduct), .version = le16_to_cpu(dev->descriptor.bcdDevice),
    };
}
#endif
