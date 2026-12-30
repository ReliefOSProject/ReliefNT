/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __USBHID_H
#define __USBHID_H
#include <linux/hid.h>
#include <linux/usb.h>

enum {
    HID_STARTED,
    HID_OPENED,
    HID_DISCONNECTED,
    HID_CLEAR_HALT,
    HID_SUSPENDED,
};

struct usbhid_device {
    struct hid_device *hid;
    struct usb_interface *intf;
    unsigned int ifnum;
    struct urb *urbin;
    u8 *inbuf;
    dma_addr_t inbuf_dma;
    unsigned int bufsize;
    unsigned int outpipe;
    unsigned long iofl;
    struct delayed_work reset_work;
    unsigned int retry_delay;
    struct mutex mutex;
};
extern const struct hid_ll_driver usb_hid_driver;
#endif
