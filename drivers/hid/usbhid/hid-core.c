/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/compiler.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/unaligned.h>
#include "usbhid.h"

static int usbhid_set_idle(struct hid_device *hid, int report, int idle, int req)
{
    struct usbhid_device *usbhid = hid->driver_data;
    struct usb_device *dev = interface_to_usbdev(usbhid->intf);
    if (req != HID_REQ_SET_IDLE)
        return -EINVAL;
    return usb_control_msg(dev, usb_sndctrlpipe(dev, 0), HID_REQ_SET_IDLE,
                           USB_TYPE_CLASS | USB_RECIP_INTERFACE, (idle << 8) | report,
                           usbhid->ifnum, NULL, 0, USB_CTRL_SET_TIMEOUT);
}

static int usbhid_parse(struct hid_device *hid)
{
    struct usbhid_device *usbhid = hid->driver_data;
    struct usb_device *dev = interface_to_usbdev(usbhid->intf);
    struct usb_host_interface *alt = usbhid->intf->cur_altsetting;
    struct hid_descriptor *desc;
    if (usb_get_extra_descriptor(alt, HID_DT_HID, &desc) &&
        (!alt->desc.bNumEndpoints || usb_get_extra_descriptor(&alt->endpoint[0], HID_DT_HID, &desc)))
        return -ENODEV;
    unsigned int size = 0;
    const size_t start = offsetof(struct hid_descriptor, desc);
    for (unsigned int i = 0; i < desc->bNumDescriptors; i++) {
        size_t pos = start + i * sizeof(struct hid_class_descriptor);
        if (pos + sizeof(struct hid_class_descriptor) > desc->bLength)
            break;
        u8 *p = (u8 *)desc + pos;
        if (p[0] == HID_DT_REPORT)
            size = get_unaligned_le16(p + 1);
    }
    if (!size || size > HID_MAX_DESCRIPTOR_SIZE)
        return -EINVAL;
    hid->version = le16_to_cpu(desc->bcdHID);
    hid->country = desc->bCountryCode;
    u8 *data = kmalloc(size, GFP_KERNEL);
    if (!data)
        return -ENOMEM;
    usbhid_set_idle(hid, 0, 0, HID_REQ_SET_IDLE);
    int ret = -EIO;
    for (int i = 0; i < 3; i++) {
        ret = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR,
                              USB_RECIP_INTERFACE | USB_DIR_IN, HID_DT_REPORT << 8,
                              usbhid->ifnum, data, size, USB_CTRL_GET_TIMEOUT);
        if (ret == (int)size || ret == -ENODEV || ret == -ESHUTDOWN)
            break;
    }
    if (ret >= 0)
        ret = ret == (int)size ? hid_parse_report(hid, data, size) : -EMSGSIZE;
    kfree(data);
    return ret;
}

static bool usbhid_polling(struct usbhid_device *usbhid)
{
    return test_bit(HID_STARTED, &usbhid->iofl) &&
           (test_bit(HID_OPENED, &usbhid->iofl) || (usbhid->hid->quirks & HID_QUIRK_ALWAYS_POLL)) &&
           !test_bit(HID_SUSPENDED, &usbhid->iofl) && !test_bit(HID_DISCONNECTED, &usbhid->iofl);
}

static void usbhid_retry(struct usbhid_device *usbhid)
{
    if (!usbhid_polling(usbhid))
        return;
    unsigned int ms = usbhid->retry_delay ?: 13;
    usbhid->retry_delay = ms < 500 ? ms * 2 : 1000;
    queue_delayed_work(system_unbound_wq, &usbhid->reset_work, msecs_to_jiffies(ms));
}

static void hid_reset(struct work_struct *work)
{
    struct usbhid_device *usbhid = container_of(to_delayed_work(work), struct usbhid_device, reset_work);
    if (!usbhid_polling(usbhid))
        return;
    if (test_and_clear_bit(HID_CLEAR_HALT, &usbhid->iofl)) {
        if (usb_clear_halt(usbhid->urbin->dev, usbhid->urbin->pipe)) {
            set_bit(HID_CLEAR_HALT, &usbhid->iofl);
            usbhid_retry(usbhid);
            return;
        }
    }
    if (usbhid_polling(usbhid) && usb_submit_urb(usbhid->urbin, GFP_KERNEL))
        usbhid_retry(usbhid);
}

static void hid_irq_in(struct urb *urb)
{
    struct hid_device *hid = urb->context;
    struct usbhid_device *usbhid = hid->driver_data;
    switch (urb->status) {
    case 0:
        usbhid->retry_delay = 0;
        if (urb->actual_length && test_bit(HID_OPENED, &usbhid->iofl))
            hid_input_report(hid, HID_INPUT_REPORT, urb->transfer_buffer, urb->actual_length, 1);
        break;
    case -ENOENT: case -ECONNRESET: case -ESHUTDOWN: case -ENODEV:
        return;
    case -EPIPE:
        set_bit(HID_CLEAR_HALT, &usbhid->iofl);
        usbhid_retry(usbhid);
        return;
    default:
        usbhid_retry(usbhid);
        return;
    }
    if (usbhid_polling(usbhid) && usb_submit_urb(urb, GFP_ATOMIC))
        usbhid_retry(usbhid);
}

static void usbhid_cancel_input(struct usbhid_device *usbhid)
{
    cancel_delayed_work_sync(&usbhid->reset_work);
    usb_kill_urb(usbhid->urbin);
    cancel_delayed_work_sync(&usbhid->reset_work);
}

static int usbhid_open(struct hid_device *hid)
{
    struct usbhid_device *usbhid = hid->driver_data;
    if (test_bit(HID_DISCONNECTED, &usbhid->iofl))
        return -ENODEV;
    set_bit(HID_OPENED, &usbhid->iofl);
    if (hid->quirks & HID_QUIRK_ALWAYS_POLL)
        return 0;
    int ret = usb_submit_urb(usbhid->urbin, GFP_KERNEL);
    if (ret)
        clear_bit(HID_OPENED, &usbhid->iofl);
    return ret;
}

static void usbhid_close(struct hid_device *hid)
{
    struct usbhid_device *usbhid = hid->driver_data;
    clear_bit(HID_OPENED, &usbhid->iofl);
    if (!(hid->quirks & HID_QUIRK_ALWAYS_POLL))
        usbhid_cancel_input(usbhid);
}

static void usbhid_stop(struct hid_device *hid)
{
    struct usbhid_device *usbhid = hid->driver_data;
    if (!test_and_clear_bit(HID_STARTED, &usbhid->iofl))
        return;
    usbhid_cancel_input(usbhid);
    usb_free_urb(usbhid->urbin);
    usb_free_coherent(interface_to_usbdev(usbhid->intf), usbhid->bufsize,
                      usbhid->inbuf, usbhid->inbuf_dma);
    usbhid->urbin = NULL;
    usbhid->inbuf = NULL;
    usbhid->outpipe = 0;
}

static int usbhid_start(struct hid_device *hid)
{
    struct usbhid_device *usbhid = hid->driver_data;
    struct usb_device *dev = interface_to_usbdev(usbhid->intf);
    struct usb_host_interface *alt = usbhid->intf->cur_altsetting;
    struct usb_endpoint_descriptor *in, *out;
    int ret = usb_find_int_in_endpoint(alt, &in);
    if (ret)
        return ret;
    if (!usb_find_int_out_endpoint(alt, &out))
        usbhid->outpipe = usb_sndintpipe(dev, usb_endpoint_num(out));
    unsigned int size = 0;
    struct hid_report *report;
    list_for_each_entry(report, &hid->report_enum[HID_INPUT_REPORT].report_list, list)
        if (hid_report_len(report) > size)
            size = hid_report_len(report);
    if (!size)
        size = usb_endpoint_maxp(in);
    if (!size || size > HID_MAX_BUFFER_SIZE)
        return -EINVAL;
    usbhid->bufsize = size < HID_MIN_BUFFER_SIZE ? HID_MIN_BUFFER_SIZE : size;
    usbhid->urbin = usb_alloc_urb(0, GFP_KERNEL);
    if (!usbhid->urbin)
        return -ENOMEM;
    usbhid->inbuf = usb_alloc_coherent(dev, usbhid->bufsize, GFP_KERNEL, &usbhid->inbuf_dma);
    if (!usbhid->inbuf) {
        usb_free_urb(usbhid->urbin);
        usbhid->urbin = NULL;
        return -ENOMEM;
    }
    usb_fill_int_urb(usbhid->urbin, dev, usb_rcvintpipe(dev, usb_endpoint_num(in)),
                     usbhid->inbuf, size, hid_irq_in, hid, in->bInterval);
    usbhid->urbin->transfer_dma = usbhid->inbuf_dma;
    usbhid->urbin->transfer_flags |= URB_NO_TRANSFER_DMA_MAP;
    set_bit(HID_STARTED, &usbhid->iofl);
    if (hid->quirks & HID_QUIRK_ALWAYS_POLL) {
        ret = usb_submit_urb(usbhid->urbin, GFP_KERNEL);
        if (ret)
            usbhid_stop(hid);
    }
    return ret;
}

static int usbhid_raw_request(struct hid_device *hid, unsigned char id, u8 *buf, size_t len,
                               unsigned char type, int req)
{
    struct usbhid_device *usbhid = hid->driver_data;
    struct usb_device *dev = interface_to_usbdev(usbhid->intf);
    bool read = req == HID_REQ_GET_REPORT;
    if ((!read && req != HID_REQ_SET_REPORT) || !len)
        return -EINVAL;
    if (!read && type == HID_OUTPUT_REPORT && (hid->quirks & HID_QUIRK_SKIP_OUTPUT_REPORT_ID))
        buf[0] = 0;
    else
        buf[0] = id;
    unsigned int skip = !buf[0];
    mutex_lock(&usbhid->mutex);
    int ret = usb_control_msg(dev, read ? usb_rcvctrlpipe(dev, 0) : usb_sndctrlpipe(dev, 0),
                              req, USB_TYPE_CLASS | USB_RECIP_INTERFACE | (read ? USB_DIR_IN : 0),
                              ((type + 1) << 8) | id, usbhid->ifnum, buf + skip, len - skip,
                              read ? USB_CTRL_GET_TIMEOUT : USB_CTRL_SET_TIMEOUT);
    mutex_unlock(&usbhid->mutex);
    return ret < 0 ? ret : ret + (int)skip;
}

static int usbhid_output_report(struct hid_device *hid, u8 *buf, size_t len)
{
    struct usbhid_device *usbhid = hid->driver_data;
    struct usb_device *dev = interface_to_usbdev(usbhid->intf);
    if (!usbhid->outpipe)
        return -ENOSYS;
    unsigned int skip = !buf[0];
    int actual;
    mutex_lock(&usbhid->mutex);
    int ret = usb_interrupt_msg(dev, usbhid->outpipe, buf + skip, len - skip, &actual, USB_CTRL_SET_TIMEOUT);
    mutex_unlock(&usbhid->mutex);
    return ret ?: actual + (int)skip;
}

const struct hid_ll_driver usb_hid_driver = {
    .parse = usbhid_parse, .start = usbhid_start, .stop = usbhid_stop,
    .open = usbhid_open, .close = usbhid_close, .raw_request = usbhid_raw_request,
    .output_report = usbhid_output_report, .idle = usbhid_set_idle,
};
EXPORT_SYMBOL_GPL(usb_hid_driver);

static int usbhid_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
    (void)id;
    struct usb_device *dev = interface_to_usbdev(intf);
    struct usb_interface_descriptor *desc = &intf->cur_altsetting->desc;
    struct usbhid_device *usbhid = devm_kzalloc(&intf->dev, sizeof(*usbhid), GFP_KERNEL);
    if (!usbhid)
        return -ENOMEM;
    struct hid_device *hid = hid_allocate_device();
    if (IS_ERR(hid))
        return PTR_ERR(hid);
    usbhid->hid = hid;
    usbhid->intf = intf;
    usbhid->ifnum = desc->bInterfaceNumber;
    INIT_DELAYED_WORK(&usbhid->reset_work, hid_reset);
    mutex_init(&usbhid->mutex);
    hid->driver_data = usbhid;
    hid->ll_driver = &usb_hid_driver;
    hid->dev.parent = &intf->dev;
    hid->bus = BUS_USB;
    hid->vendor = le16_to_cpu(dev->descriptor.idVendor);
    hid->product = le16_to_cpu(dev->descriptor.idProduct);
    hid->version = le16_to_cpu(dev->descriptor.bcdDevice);
    if (desc->bInterfaceProtocol == USB_INTERFACE_PROTOCOL_MOUSE)
        hid->type = HID_TYPE_USBMOUSE;
    else if (!desc->bInterfaceProtocol)
        hid->type = HID_TYPE_USBNONE;
    if (dev->manufacturer || dev->product)
        snprintf(hid->name, sizeof(hid->name), "%s%s%s", dev->manufacturer ?: "",
                 dev->manufacturer && dev->product ? " " : "", dev->product ?: "");
    else
        snprintf(hid->name, sizeof(hid->name), "HID %04x:%04x", hid->vendor, hid->product);
    if (dev->serial)
        strscpy(hid->uniq, dev->serial, sizeof(hid->uniq));
    int n = usb_make_path(dev, hid->phys, sizeof(hid->phys));
    if (n >= 0)
        snprintf(hid->phys + n, sizeof(hid->phys) - n, "/input%u", usbhid->ifnum);
    usb_set_intfdata(intf, hid);
    int ret = hid_add_device(hid);
    if (ret) {
        usb_set_intfdata(intf, NULL);
        hid_destroy_device(hid);
    }
    return ret;
}

static void usbhid_disconnect(struct usb_interface *intf)
{
    struct hid_device *hid = usb_get_intfdata(intf);
    struct usbhid_device *usbhid = hid->driver_data;
    usb_set_intfdata(intf, NULL);
    set_bit(HID_DISCONNECTED, &usbhid->iofl);
    hid_destroy_device(hid);
}

static int usbhid_suspend(struct usb_interface *intf, pm_message_t message)
{
    (void)message;
    struct hid_device *hid = usb_get_intfdata(intf);
    struct usbhid_device *usbhid = hid->driver_data;
    set_bit(HID_SUSPENDED, &usbhid->iofl);
    if (test_bit(HID_STARTED, &usbhid->iofl))
        usbhid_cancel_input(usbhid);
    return 0;
}

static int usbhid_resume(struct usb_interface *intf)
{
    struct hid_device *hid = usb_get_intfdata(intf);
    struct usbhid_device *usbhid = hid->driver_data;
    clear_bit(HID_SUSPENDED, &usbhid->iofl);
    return usbhid_polling(usbhid) ? usb_submit_urb(usbhid->urbin, GFP_NOIO) : 0;
}

static const struct usb_device_id hid_usb_ids[] = {
    { .match_flags = USB_DEVICE_ID_MATCH_INT_CLASS, .bInterfaceClass = USB_INTERFACE_CLASS_HID },
    {}
};
MODULE_DEVICE_TABLE(usb, hid_usb_ids);

static struct usb_driver hid_driver = {
    .name = "usbhid",
    .id_table = hid_usb_ids,
    .probe = usbhid_probe, .disconnect = usbhid_disconnect,
    .suspend = usbhid_suspend, .resume = usbhid_resume, .reset_resume = usbhid_resume,
    .supports_autosuspend = 1,
};
module_usb_driver(hid_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("USB HID transport");
