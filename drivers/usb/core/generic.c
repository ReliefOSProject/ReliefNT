/* SPDX-License-Identifier: Apache-2.0 */
#include "usb.h"
#include <linux/errno.h>

/** @brief Select a configuration within the port power budget.
 * Prefer a standard interface over a vendor-specific fallback.
 */
int usb_choose_configuration(struct usb_device *udev)
{
    int fallback = -ENODEV;
    for (unsigned int i = 0; i < udev->descriptor.bNumConfigurations; ++i) {
        struct usb_host_config *conf = &udev->config[i];
        unsigned int power = usb_get_max_power(udev, conf);
        if (udev->bus_mA && power > udev->bus_mA) continue;
        if (fallback < 0) fallback = conf->desc.bConfigurationValue;
        if (udev->descriptor.bDeviceClass != USB_CLASS_VENDOR_SPEC &&
            (!conf->desc.bNumInterfaces ||
             conf->intf_cache[0]->altsetting[0].desc.bInterfaceClass != USB_CLASS_VENDOR_SPEC))
            return conf->desc.bConfigurationValue;
    }
    return fallback;
}
EXPORT_SYMBOL_GPL(usb_choose_configuration);
