/* SPDX-License-Identifier: Apache-2.0 */
#ifndef USB_CORE_USB_H
#define USB_CORE_USB_H
#include <linux/usb/hcd.h>
static inline unsigned int usb_get_max_power(struct usb_device *dev,
                                              struct usb_host_config *config)
{
    return config->desc.bMaxPower * (dev->speed >= USB_SPEED_SUPER ? 8u : 2u);
}
extern const struct class usbmisc_class;
struct usb_interface *usb_alloc_interface(struct usb_device *dev, struct usb_host_config *config,
                                           unsigned int index);
void release_devnum(struct usb_device *udev);
void usb_disable_device(struct usb_device *dev, int skip_ep0);
int usb_hub_init(void);
void usb_hub_cleanup(void);
int rh_urb_enqueue(struct usb_hcd *hcd, struct urb *urb);
int rh_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status);
int usb_major_init(void);
void usb_major_cleanup(void);
#endif
