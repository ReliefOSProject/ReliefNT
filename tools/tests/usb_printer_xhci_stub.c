/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/usb_printer.h>
#include <linux/errno.h>

/* Existing xHCI lifecycle fixtures exercise non-printer interfaces. */
int usb_printer_probe(struct usb_device *device, uint8_t interface_number,
                      struct usb_endpoint in, struct usb_endpoint out,
                      struct usb_printer **result)
{
    (void)device;
    (void)interface_number;
    (void)in;
    (void)out;
    if (result) *result = NULL;
    return -EOPNOTSUPP;
}

int usb_printer_disconnect(struct usb_printer *printer)
{
    (void)printer;
    return 0;
}

void usb_printer_release(struct usb_printer *printer)
{
    (void)printer;
}
