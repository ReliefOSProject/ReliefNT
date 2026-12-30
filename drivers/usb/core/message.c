/* SPDX-License-Identifier: Apache-2.0 */
#include "usb.h"
#include <linux/completion.h>
#include <linux/errno.h>
#include <linux/string.h>

static void message_done(struct urb *urb)
{
    complete(urb->context);
}

/* Keep both the request and its completion alive through cancellation.
 * A host may transfer ownership back even before usb_submit_urb returns. */
static int submit_and_wait(struct urb *urb, int timeout, int *actual)
{
    DECLARE_COMPLETION_ONSTACK(finished);
    urb->context = &finished;
    int rc = usb_submit_urb(urb, GFP_NOIO);
    if (!rc) {
        if (!timeout) {
            wait_for_completion(&finished);
            rc = urb->status;
        } else if (wait_for_completion_timeout(&finished, msecs_to_jiffies(timeout))) {
            rc = urb->status;
        } else {
            usb_kill_urb(urb);
            rc = urb->status == -ENOENT ? -ETIMEDOUT : urb->status;
        }
    }
    if (actual) *actual = urb->actual_length;
    usb_free_urb(urb);
    return rc;
}

/** @brief Submit a synchronous USB control request in sleepable context.
 * @return Actual byte count (including short IN packets) or negative errno.
 */
int usb_control_msg(struct usb_device *dev, unsigned int pipe, u8 request, u8 type,
                    u16 value, u16 index, void *data, u16 size, int timeout)
{
    struct usb_ctrlrequest *setup = kmalloc(sizeof(*setup), GFP_NOIO);
    if (!setup) return -ENOMEM;
    *setup = (struct usb_ctrlrequest) {
        .bRequestType = type, .bRequest = request,
        .wValue = cpu_to_le16(value), .wIndex = cpu_to_le16(index), .wLength = cpu_to_le16(size),
    };
    int rc = -ENOMEM, actual = 0;
    struct urb *urb = usb_alloc_urb(0, GFP_NOIO);
    if (urb) {
        usb_fill_control_urb(urb, dev, pipe, (u8 *)setup, data, size, message_done, NULL);
        rc = submit_and_wait(urb, timeout, &actual);
    }
    kfree(setup);
    return rc ? rc : actual;
}
EXPORT_SYMBOL_GPL(usb_control_msg);

/** @brief Transfer a bulk or interrupt message and return its byte count separately.
 * @param timeout Milliseconds, zero for no deadline. @return Zero or negative errno.
 */
int usb_bulk_msg(struct usb_device *dev, unsigned int pipe, void *data, int len,
                 int *actual_length, int timeout)
{
    struct usb_host_endpoint *ep = usb_pipe_endpoint(dev, pipe);
    if (!ep || len < 0) return -EINVAL;
    struct urb *urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!urb) return -ENOMEM;
    if (usb_endpoint_xfer_int(&ep->desc)) {
        pipe = (pipe & ~(3u << 30)) | (PIPE_INTERRUPT << 30);
        usb_fill_int_urb(urb, dev, pipe, data, len, message_done, NULL, ep->desc.bInterval);
    } else {
        usb_fill_bulk_urb(urb, dev, pipe, data, len, message_done, NULL);
    }
    return submit_and_wait(urb, timeout, actual_length);
}
EXPORT_SYMBOL_GPL(usb_bulk_msg);

int usb_interrupt_msg(struct usb_device *dev, unsigned int pipe, void *data, int len,
                      int *actual_length, int timeout)
{
    return usb_bulk_msg(dev, pipe, data, len, actual_length, timeout);
}
EXPORT_SYMBOL_GPL(usb_interrupt_msg);

void usb_reset_endpoint(struct usb_device *dev, unsigned int addr)
{
    unsigned int index = addr & USB_ENDPOINT_NUMBER_MASK;
    struct usb_host_endpoint *ep = (addr & USB_DIR_IN) ? dev->ep_in[index] : dev->ep_out[index];
    usb_hcd_reset_endpoint(dev, ep);
}
EXPORT_SYMBOL_GPL(usb_reset_endpoint);

int usb_clear_halt(struct usb_device *dev, int pipe)
{
    unsigned int addr = usb_pipeendpoint(pipe) | usb_pipein(pipe);
    int rc = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_CLEAR_FEATURE,
                             USB_RECIP_ENDPOINT, USB_ENDPOINT_HALT, addr, NULL, 0, USB_CTRL_SET_TIMEOUT);
    if (rc < 0) return rc;
    usb_reset_endpoint(dev, addr);
    return 0;
}
EXPORT_SYMBOL_GPL(usb_clear_halt);

int usb_get_descriptor(struct usb_device *dev, u8 type, u8 index, void *buf, int size)
{
    if (!buf || size <= 0 || size > UINT16_MAX) return -EINVAL;
    memset(buf, 0, size);
    int rc = -ENODATA;
    for (unsigned int i = 0; i < 3; ++i) {
        rc = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR,
                             USB_DIR_IN, (type << 8) | index, 0, buf, size, USB_CTRL_GET_TIMEOUT);
        if (rc <= 0 && rc != -ETIMEDOUT) continue;
        if (rc > 1 && ((u8 *)buf)[1] != type) { rc = -ENODATA; continue; }
        break;
    }
    return rc;
}
EXPORT_SYMBOL_GPL(usb_get_descriptor);

int usb_get_current_frame_number(struct usb_device *dev)
{
    struct usb_hcd *hcd = bus_to_hcd(dev->bus);
    if (!HCD_RH_RUNNING(hcd)) return -ESHUTDOWN;
    return hcd->driver->get_frame_number ? hcd->driver->get_frame_number(hcd) : -EOPNOTSUPP;
}
EXPORT_SYMBOL_GPL(usb_get_current_frame_number);

static void usb_disable_endpoint(struct usb_device *udev, struct usb_host_endpoint *ep)
{
    if (!ep) return;
    unsigned int n = usb_endpoint_num(&ep->desc);
    ep->enabled = 0;
    if (udev->ep_in[n] == ep) udev->ep_in[n] = NULL;
    if (udev->ep_out[n] == ep) udev->ep_out[n] = NULL;
    usb_hcd_flush_endpoint(udev, ep);
    usb_hcd_disable_endpoint(udev, ep);
}

static void usb_disable_interface(struct usb_device *dev, struct usb_interface *intf)
{
    struct usb_host_interface *alt = intf->cur_altsetting;
    for (unsigned int i = 0; i < alt->desc.bNumEndpoints; ++i)
        usb_disable_endpoint(dev, &alt->endpoint[i]);
}

static int usb_enable_interface(struct usb_device *dev, struct usb_interface *intf)
{
    struct usb_host_interface *alt = intf->cur_altsetting;
    for (unsigned int i = 0; i < alt->desc.bNumEndpoints; ++i) {
        struct usb_host_endpoint *ep = &alt->endpoint[i];
        unsigned int n = usb_endpoint_num(&ep->desc);
        bool both = usb_endpoint_xfer_control(&ep->desc);
        bool in = usb_endpoint_dir_in(&ep->desc);
        if (((in || both) && dev->ep_in[n]) || ((!in || both) && dev->ep_out[n])) return -EINVAL;
        usb_hcd_reset_endpoint(dev, ep);
        if (in || both) dev->ep_in[n] = ep;
        if (!in || both) dev->ep_out[n] = ep;
        ep->enabled = 1;
    }
    return 0;
}

/** @brief Withdraw interfaces while descriptor references are still valid.
 * @param skip_ep0 Leave endpoint zero available for a configuration request.
 */
void usb_disable_device(struct usb_device *udev, int skip_ep0)
{
    struct usb_host_config *config = udev->actconfig;
    if (config) {
        for (unsigned int i = 0; i < config->desc.bNumInterfaces; ++i)
            config->interface[i]->unregistering = 1;
        for (unsigned int i = config->desc.bNumInterfaces; i; --i) {
            struct device *dev = &config->interface[i - 1]->dev;
            if (device_is_registered(dev)) device_del(dev);
            else device_release_driver(dev);
        }
        for (unsigned int i = 1; i < 16; ++i) {
            usb_disable_endpoint(udev, udev->ep_in[i]);
            usb_disable_endpoint(udev, udev->ep_out[i]);
        }
        usb_hcd_alloc_bandwidth(udev, NULL, NULL, NULL);
        udev->actconfig = NULL;
        for (unsigned int i = 0; i < config->desc.bNumInterfaces; ++i) {
            usb_put_intf(config->interface[i]);
            config->interface[i] = NULL;
        }
        if (udev->state == USB_STATE_CONFIGURED) usb_set_device_state(udev, USB_STATE_ADDRESS);
    }
    if (!skip_ep0) usb_disable_endpoint(udev, &udev->ep0);
}

/** @brief Change the active alternate and restore scheduling on control failure. */
int usb_set_interface(struct usb_device *dev, int ifnum, int alternate)
{
    if (dev->state == USB_STATE_SUSPENDED) return -EHOSTUNREACH;
    struct usb_interface *intf = usb_ifnum_to_if(dev, ifnum);
    if (!intf || intf->unregistering) return -EINVAL;
    struct usb_host_interface *old = intf->cur_altsetting;
    struct usb_host_interface *alt = usb_altnum_to_altsetting(intf, alternate);
    if (!alt) return -EINVAL;
    for (unsigned int i = 0; i < alt->desc.bNumEndpoints; ++i) {
        struct usb_host_endpoint *ep = &alt->endpoint[i];
        unsigned int n = usb_endpoint_num(&ep->desc);
        struct usb_host_endpoint *used = usb_endpoint_dir_in(&ep->desc) ? dev->ep_in[n] : dev->ep_out[n];
        if (used) {
            unsigned int j = 0;
            while (j < old->desc.bNumEndpoints && used != &old->endpoint[j]) ++j;
            if (j == old->desc.bNumEndpoints) return -EBUSY;
        }
    }
    int rc = usb_hcd_alloc_bandwidth(dev, NULL, old, alt);
    if (rc) return rc;
    rc = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_SET_INTERFACE,
                         USB_RECIP_INTERFACE, alternate, ifnum, NULL, 0, USB_CTRL_SET_TIMEOUT);
    bool manual = rc == -EPIPE && intf->num_altsetting == 1;
    if (rc < 0 && !manual) {
        usb_hcd_alloc_bandwidth(dev, NULL, alt, old);
        return rc;
    }
    usb_disable_interface(dev, intf);
    intf->cur_altsetting = alt;
    rc = usb_enable_interface(dev, intf);
    if (rc) return rc;
    if (manual) {
        for (unsigned int i = 0; i < alt->desc.bNumEndpoints; ++i) {
            struct usb_endpoint_descriptor *ep = &alt->endpoint[i].desc;
            int pipe = usb_sndctrlpipe(dev, usb_endpoint_num(ep));
            usb_clear_halt(dev, pipe | (ep->bEndpointAddress & USB_DIR_IN));
        }
    }
    return 0;
}
EXPORT_SYMBOL_GPL(usb_set_interface);

static int set_config_request(struct usb_device *dev, int value)
{
    return usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_SET_CONFIGURATION,
                           USB_RECIP_DEVICE, value, 0, NULL, 0, USB_CTRL_SET_TIMEOUT);
}

/** @brief Set a USB configuration by descriptor value. The caller holds the device lock.
 * A negative one always deconfigures the device. New interfaces are fully initialized
 * before any driver can probe the first interface of a composite device.
 */
int usb_set_configuration(struct usb_device *dev, int configuration)
{
    if (dev->state == USB_STATE_SUSPENDED) return -EHOSTUNREACH;
    if (dev->state != USB_STATE_ADDRESS && dev->state != USB_STATE_CONFIGURED) return -ENODEV;
    struct usb_host_config *config = NULL;
    if (!dev->authorized || configuration == -1) configuration = 0;
    else {
        for (unsigned int i = 0; i < dev->descriptor.bNumConfigurations; ++i)
            if (dev->config[i].desc.bConfigurationValue == configuration) {
                config = &dev->config[i];
                break;
            }
        if (!config && configuration) return -EINVAL;
    }
    struct usb_interface *interfaces[USB_MAXINTERFACES] = {0};
    unsigned int n = config ? config->desc.bNumInterfaces : 0;
    int rc = -ENOMEM;
    for (unsigned int i = 0; i < n; ++i) {
        interfaces[i] = usb_alloc_interface(dev, config, i);
        if (!interfaces[i]) goto release;
    }
    usb_disable_device(dev, 1);
    if (config) {
        rc = usb_hcd_alloc_bandwidth(dev, config, NULL, NULL);
        if (rc) goto release;
    }
    rc = set_config_request(dev, configuration);
    if (rc < 0) {
        if (config) {
            dev->actconfig = config;
            for (unsigned int i = 0; i < n; ++i) config->interface[i] = interfaces[i];
            usb_disable_device(dev, 1);
        }
        return rc;
    }
    if (!config) return 0;
    dev->actconfig = config;
    for (unsigned int i = 0; i < n; ++i) config->interface[i] = interfaces[i];
    for (unsigned int i = 0; i < n; ++i) {
        rc = usb_enable_interface(dev, interfaces[i]);
        if (rc) goto fail;
    }
    usb_set_device_state(dev, USB_STATE_CONFIGURED);
    for (unsigned int i = 0; i < n; ++i) {
        rc = device_add(&interfaces[i]->dev);
        if (rc) goto fail;
    }
    return 0;
fail:
    usb_disable_device(dev, 1);
    set_config_request(dev, 0);
    return rc;
release:
    for (unsigned int i = 0; i < n; ++i) usb_put_intf(interfaces[i]);
    return rc;
}
EXPORT_SYMBOL_GPL(usb_set_configuration);

/** @brief Restore the current configuration without unbinding interface drivers. */
int usb_reset_configuration(struct usb_device *dev)
{
    if (dev->state == USB_STATE_SUSPENDED) return -EHOSTUNREACH;
    struct usb_host_config *config = dev->actconfig;
    if (!config) return -EINVAL;
    int rc = usb_hcd_alloc_bandwidth(dev, config, NULL, NULL);
    if (rc) return rc;
    rc = set_config_request(dev, config->desc.bConfigurationValue);
    if (rc < 0) return rc;
    for (unsigned int i = 0; i < config->desc.bNumInterfaces; ++i)
        usb_disable_interface(dev, config->interface[i]);
    for (unsigned int i = 0; i < config->desc.bNumInterfaces; ++i) {
        struct usb_interface *intf = config->interface[i];
        intf->cur_altsetting = usb_altnum_to_altsetting(intf, 0);
        if (!intf->cur_altsetting) intf->cur_altsetting = intf->altsetting;
        rc = usb_enable_interface(dev, intf);
        if (rc) return rc;
    }
    return 0;
}
EXPORT_SYMBOL_GPL(usb_reset_configuration);
