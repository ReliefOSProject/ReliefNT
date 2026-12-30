/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/hid.h>
#include <linux/usb/input.h>
#include <linux/sprintf.h>

static const unsigned short buttons[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA };

struct usb_mouse {
    char name[128], phys[64];
    struct usb_device *usbdev;
    struct input_dev *dev;
    struct urb *irq;
    s8 *data;
    dma_addr_t data_dma;
};

static void usb_mouse_irq(struct urb *urb)
{
    struct usb_mouse *mouse = urb->context;
    const s8 *data = mouse->data;
    switch (urb->status) {
    case -ECONNRESET: case -ENOENT: case -ESHUTDOWN: case -ENODEV:
        return;
    case 0:
        if (urb->actual_length < 3) break;
        for (unsigned int i = 0; i < ARRAY_SIZE(buttons); ++i)
            input_report_key(mouse->dev, buttons[i], data[0] & BIT(i));
        input_report_rel(mouse->dev, REL_X, data[1]);
        input_report_rel(mouse->dev, REL_Y, data[2]);
        if (urb->actual_length >= 4) input_report_rel(mouse->dev, REL_WHEEL, data[3]);
        input_sync(mouse->dev);
        break;
    }
    usb_submit_urb(urb, GFP_ATOMIC);
}

static int usb_mouse_open(struct input_dev *dev)
{
    struct usb_mouse *mouse = input_get_drvdata(dev);
    return usb_submit_urb(mouse->irq, GFP_KERNEL) ? -EIO : 0;
}

static void usb_mouse_close(struct input_dev *dev)
{
    struct usb_mouse *mouse = input_get_drvdata(dev);
    usb_kill_urb(mouse->irq);
}

static int usb_mouse_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
    struct usb_device *udev = interface_to_usbdev(intf);
    struct usb_host_interface *alt = intf->cur_altsetting;
    struct usb_endpoint_descriptor *ep;
    (void)id;
    if (alt->desc.bNumEndpoints != 1 || usb_find_common_endpoints(alt, NULL, NULL, &ep, NULL))
        return -ENODEV;
    unsigned int length = usb_endpoint_maxp(ep);
    if (length < 3) return -ENODEV;
    if (length > 8) length = 8;
    struct usb_mouse *mouse = kzalloc(sizeof(*mouse), GFP_KERNEL);
    if (!mouse) return -ENOMEM;
    int err = -ENOMEM;
    struct input_dev *dev = input_allocate_device();
    mouse->dev = dev;
    mouse->usbdev = udev;
    mouse->irq = usb_alloc_urb(0, GFP_KERNEL);
    mouse->data = usb_alloc_coherent(udev, 8, GFP_KERNEL, &mouse->data_dma);
    if (!dev || !mouse->irq || !mouse->data) goto fail;
    int n = usb_make_path(udev, mouse->phys, sizeof(mouse->phys));
    if (n < 0) { err = n; goto fail; }
    snprintf(mouse->phys + n, sizeof(mouse->phys) - n, "/input%u", alt->desc.bInterfaceNumber);
    snprintf(mouse->name, sizeof(mouse->name), "%s%s%s", udev->manufacturer ?: "",
             udev->manufacturer ? " " : "", udev->product ?: "USB HID Boot Mouse");
    dev->name = mouse->name;
    dev->phys = mouse->phys;
    dev->dev.parent = &intf->dev;
    usb_to_input_id(udev, &dev->id);
    input_set_drvdata(dev, mouse);
    dev->open = usb_mouse_open;
    dev->close = usb_mouse_close;
    for (unsigned int i = 0; i < ARRAY_SIZE(buttons); ++i)
        input_set_capability(dev, EV_KEY, buttons[i]);
    input_set_capability(dev, EV_REL, REL_X);
    input_set_capability(dev, EV_REL, REL_Y);
    input_set_capability(dev, EV_REL, REL_WHEEL);
    usb_fill_int_urb(mouse->irq, udev, usb_rcvintpipe(udev, usb_endpoint_num(ep)),
                     mouse->data, length, usb_mouse_irq, mouse, ep->bInterval);
    mouse->irq->transfer_dma = mouse->data_dma;
    mouse->irq->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
    err = input_register_device(dev);
    if (err) goto fail;
    usb_set_intfdata(intf, mouse);
    return 0;
fail:
    input_free_device(dev);
    usb_free_urb(mouse->irq);
    usb_free_coherent(udev, 8, mouse->data, mouse->data_dma);
    kfree(mouse);
    return err;
}

static void usb_mouse_disconnect(struct usb_interface *intf)
{
    struct usb_mouse *mouse = usb_get_intfdata(intf);
    usb_set_intfdata(intf, NULL);
    input_unregister_device(mouse->dev);
    usb_free_urb(mouse->irq);
    usb_free_coherent(mouse->usbdev, 8, mouse->data, mouse->data_dma);
    kfree(mouse);
}

static const struct usb_device_id usb_mouse_id_table[] = {
    { USB_INTERFACE_INFO(USB_INTERFACE_CLASS_HID, USB_INTERFACE_SUBCLASS_BOOT, USB_INTERFACE_PROTOCOL_MOUSE) },
    { }
};
MODULE_DEVICE_TABLE(usb, usb_mouse_id_table);
static struct usb_driver usb_mouse_driver = {
    .name = "usbmouse", .id_table = usb_mouse_id_table,
    .probe = usb_mouse_probe, .disconnect = usb_mouse_disconnect,
};
module_usb_driver(usb_mouse_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("USB boot protocol mouse");
