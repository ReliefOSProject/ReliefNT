/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "usb.h"
#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/string.h>

/** @brief Publish an addressed child and its configured interfaces in parent-first order.
 * @param udev Referenced child of a registered hub. Caller serializes port changes.
 * @return Zero or a negative errno. The port still owns its reference on error.
 */
int usb_new_device(struct usb_device *udev)
{
    if (!udev || udev->state != USB_STATE_ADDRESS) return -EINVAL;
    int ret = usb_get_configuration(udev);
    if (ret) return ret;
    unsigned long flags;
    kernel_execution_lock_irqsave(&flags);
    if (udev->state == USB_STATE_NOTATTACHED) ret = -ENODEV;
    else ret = device_add(&udev->dev);
    if (!ret) {
        int choice = usb_choose_configuration(udev);
        ret = choice < 0 ? choice : usb_set_configuration(udev, choice);
        if (ret) {
            usb_disable_device(udev, 1);
            device_del(&udev->dev);
            usb_set_device_state(udev, USB_STATE_ADDRESS);
        }
    }
    kernel_execution_unlock_irqrestore(flags);
    return ret;
}

/** @brief Withdraw a port's interfaces and device before dropping its reference.
 * @param pdev Port storage, cleared on entry. Driver-held references remain valid.
 * @par Context
 * Sleepable hub worker context. Disconnect callbacks may drain in-flight I/O.
 */
void usb_disconnect(struct usb_device **pdev)
{
    if (!pdev || !*pdev) return;
    struct usb_device *udev = *pdev;
    *pdev = NULL;
    usb_set_device_state(udev, USB_STATE_NOTATTACHED);

    /* Complete outstanding USB requests before a disconnect callback waits
     * for its callers. This also releases synchronous storage requests
     * blocked in the transport after the underlying hub disappears. */
    for (unsigned int i = 0; i < ARRAY_SIZE(udev->ep_in); ++i) {
        usb_hcd_flush_endpoint(udev, udev->ep_in[i]);
        if (udev->ep_out[i] != udev->ep_in[i])
            usb_hcd_flush_endpoint(udev, udev->ep_out[i]);
    }

    /* Hub unbind recurses into child ports and may sleep. */
    usb_disable_device(udev, 0);
    if (device_is_registered(&udev->dev)) device_del(&udev->dev);
    release_devnum(udev);
    struct usb_hcd *hcd = bus_to_hcd(udev->bus);
    if (udev->parent && hcd->driver->free_dev) hcd->driver->free_dev(hcd, udev);
    usb_put_dev(udev);
}

struct usb_port {
    struct usb_device *child;
    unsigned int portnum;
};

struct usb_hub {
    struct usb_device *hdev;
    struct usb_tt tt;
    struct urb *urb;
    struct delayed_work events;
    unsigned long event_bits;
    bool disconnected;
    u8 buffer[1 + USB_MAXCHILDREN / 8];
    struct usb_port ports[];
};

struct usb_device *usb_hub_find_child(struct usb_device *hdev, int port1)
{
    if (port1 < 1 || port1 > hdev->maxchild || !hdev->actconfig) return NULL;
    struct usb_interface *intf = hdev->actconfig->interface[0];
    if (!intf || intf->cur_altsetting->desc.bInterfaceClass != USB_CLASS_HUB) return NULL;
    struct usb_hub *hub = usb_get_intfdata(intf);
    return hub ? hub->ports[port1 - 1].child : NULL;
}
EXPORT_SYMBOL_GPL(usb_hub_find_child);

static int port_feature(struct usb_device *hub, int port, u8 request, u16 value)
{
    return usb_control_msg(hub, usb_sndctrlpipe(hub, 0), request, USB_RT_PORT, value,
                           port, NULL, 0, USB_CTRL_SET_TIMEOUT);
}

static int hub_port_status(struct usb_device *hub, int port, u16 *status, u16 *change)
{
    struct usb_port_status s = {0};
    int rc = usb_control_msg(hub, usb_rcvctrlpipe(hub, 0), USB_REQ_GET_STATUS,
                             USB_DIR_IN | USB_RT_PORT, 0, port, &s, 4, USB_CTRL_GET_TIMEOUT);
    if (rc != 4) return rc < 0 ? rc : -EPROTO;
    *status = le16_to_cpu(s.wPortStatus);
    *change = le16_to_cpu(s.wPortChange);
    return 0;
}

/* The new enumeration scheme probes EP0 before the address request. Read up
 * to one full-speed maximum packet and accept a short descriptor prefix. */
static int hub_read_ep0(struct usb_device *dev, bool before_address)
{
    u8 raw[64];
    int rc = usb_get_descriptor(dev, USB_DT_DEVICE, 0, raw, before_address ? sizeof(raw) : 8);
    if (rc < 8 || raw[0] != USB_DT_DEVICE_SIZE || raw[1] != USB_DT_DEVICE)
        return rc < 0 ? rc : -EPROTO;
    unsigned int packet = raw[7];
    if (dev->speed >= USB_SPEED_SUPER) {
        if (packet != 9) return -EPROTO;
        packet = 512;
    } else if ((packet != 8 && packet != 16 && packet != 32 && packet != 64) ||
               (dev->speed == USB_SPEED_LOW && packet != 8) ||
               (dev->speed == USB_SPEED_HIGH && packet != 64)) return -EPROTO;
    if (packet != (unsigned int)usb_endpoint_maxp(&dev->ep0.desc)) {
        dev->ep0.desc.wMaxPacketSize = cpu_to_le16(packet);
        usb_hcd_reset_endpoint(dev, &dev->ep0);
    }
    return 0;
}

static int hub_port_reset(struct usb_device *hub, int port, struct usb_device *child)
{
    int rc = port_feature(hub, port, USB_REQ_SET_FEATURE, USB_PORT_FEAT_RESET);
    if (rc < 0) return rc;
    for (int i = 0; i < 50; ++i) {
        u16 status, change;
        msleep(i ? 20 : 10);
        rc = hub_port_status(hub, port, &status, &change);
        if (rc) return rc;
        if (!(status & USB_PORT_STAT_CONNECTION)) return -ENODEV;
        if ((status & USB_PORT_STAT_RESET) || !(status & USB_PORT_STAT_ENABLE)) continue;
        port_feature(hub, port, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_RESET);
        if (hub->speed >= USB_SPEED_SUPER) child->speed = USB_SPEED_SUPER;
        else if (status & USB_PORT_STAT_HIGH_SPEED) child->speed = USB_SPEED_HIGH;
        else if (status & USB_PORT_STAT_LOW_SPEED) child->speed = USB_SPEED_LOW;
        else child->speed = USB_SPEED_FULL;
        usb_set_device_state(child, USB_STATE_DEFAULT);
        msleep(10);
        return 0;
    }
    return -ETIMEDOUT;
}

/* All hubs on one bus share address zero. Release it once the assigned
 * address responds, before probing any driver or walking a downstream hub. */
static int hub_port_init(struct usb_hub *hub, struct usb_device *child)
{
    struct usb_hcd *hcd = bus_to_hcd(child->bus);
    struct usb_device *parent = hub->hdev;
    int rc = hub_port_reset(parent, child->portnum, child);
    if (rc) return rc;
    if (child->speed < USB_SPEED_HIGH) {
        if (parent->tt) {
            child->tt = parent->tt;
            child->ttport = parent->ttport;
        } else if (parent->speed == USB_SPEED_HIGH) {
            child->tt = &hub->tt;
            child->ttport = child->portnum;
        }
    }
    unsigned int packet = child->speed >= USB_SPEED_SUPER ? 512 :
                          child->speed == USB_SPEED_LOW ? 8 : 64;
    child->ep0.desc.wMaxPacketSize = cpu_to_le16(packet);
    bool new_scheme = child->speed < USB_SPEED_SUPER;
    if (new_scheme) {
        enum usb_device_speed speed = child->speed;
        if (hcd->driver->enable_device) {
            rc = hcd->driver->enable_device(hcd, child);
            if (rc) return rc;
        }
        rc = hub_read_ep0(child, true);
        if (rc) return rc;
        rc = hub_port_reset(parent, child->portnum, child);
        if (rc || child->speed != speed) return rc ? rc : -ENODEV;
    }
    if (hcd->driver->address_device) {
        rc = hcd->driver->address_device(hcd, child, USB_CTRL_SET_TIMEOUT);
    } else {
        rc = usb_control_msg(child, usb_sndctrlpipe(child, 0), USB_REQ_SET_ADDRESS,
                             USB_RECIP_DEVICE, child->devnum, 0, NULL, 0, USB_CTRL_SET_TIMEOUT);
        if (!rc) child->devaddr = child->devnum;
    }
    if (rc) return rc;
    usb_set_device_state(child, USB_STATE_ADDRESS);
    msleep(2);
    if (!new_scheme) {
        rc = hub_read_ep0(child, false);
        if (rc) return rc;
    }
    rc = usb_get_descriptor(child, USB_DT_DEVICE, 0, &child->descriptor, USB_DT_DEVICE_SIZE);
    if (rc != USB_DT_DEVICE_SIZE || child->descriptor.bLength != USB_DT_DEVICE_SIZE ||
        !child->descriptor.bNumConfigurations) return rc < 0 ? rc : -EPROTO;
    return 0;
}

static void port_event(struct usb_hub *hub, struct usb_port *port)
{
    struct usb_device *hdev = hub->hdev;
    struct usb_hcd *hcd = bus_to_hcd(hdev->bus);
    int n = port->portnum;
    u16 status, change;
    int rc = hub_port_status(hdev, n, &status, &change);
    if (rc) return;
    for (unsigned int i = 0; i < 5; ++i)
        if (change & BIT(i)) port_feature(hdev, n, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_CONNECTION + i);
    if (hdev->speed >= USB_SPEED_SUPER) {
        if (change & USB_PORT_STAT_C_BH_RESET)
            port_feature(hdev, n, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_BH_PORT_RESET);
        if (change & USB_PORT_STAT_C_LINK_STATE)
            port_feature(hdev, n, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_PORT_LINK_STATE);
        if (change & USB_PORT_STAT_C_CONFIG_ERROR)
            port_feature(hdev, n, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_C_PORT_CONFIG_ERROR);
    }
    if (port->child && (!(status & USB_PORT_STAT_CONNECTION) ||
        (change & USB_PORT_STAT_C_CONNECTION) || !(status & USB_PORT_STAT_ENABLE)))
        usb_disconnect(&port->child);
    if (!(status & USB_PORT_STAT_CONNECTION) || port->child ||
        (status & USB_PORT_STAT_OVERCURRENT)) return;
    msleep(100);
    if (!HCD_RH_RUNNING(hcd) || __atomic_load_n(&hub->disconnected, __ATOMIC_ACQUIRE)) return;
    struct usb_device *child = usb_alloc_dev(hdev, hdev->bus, n);
    if (!child) return;
    child->bus_mA = hdev->bus_mA;
    usb_set_device_state(child, USB_STATE_POWERED);
    mutex_lock(hcd->address0_mutex);
    rc = hub_port_init(hub, child);
    if (rc) port_feature(hdev, n, USB_REQ_CLEAR_FEATURE, USB_PORT_FEAT_ENABLE);
    mutex_unlock(hcd->address0_mutex);
    if (!rc) {
        port->child = child;
        rc = usb_new_device(child);
    }
    if (rc) {
        port->child = NULL;
        pr_warn("[usb] %s port %d enumeration failed (%d)\n", dev_name(&hdev->dev), n, rc);
        usb_disconnect(&child);
        return;
    }
    pr_info("[usb] %s %s device %d using %s vid=%04x pid=%04x addr=%u controller=%s\n", dev_name(&child->dev),
            usb_speed_string(child->speed), child->devnum, hcd->driver->description,
            le16_to_cpu(child->descriptor.idVendor), le16_to_cpu(child->descriptor.idProduct),
            child->devaddr, dev_name(child->bus->controller));
}

static void hub_event(struct work_struct *work)
{
    struct usb_hub *hub = container_of(to_delayed_work(work), struct usb_hub, events);
    struct usb_device *dev = hub->hdev;
    if (__atomic_load_n(&hub->disconnected, __ATOMIC_ACQUIRE)) return;
    if (hub->urb->status == -EPIPE && usb_clear_halt(dev, hub->urb->pipe)) return;
    if (hub->event_bits & 1) {
        struct usb_hub_status status = {0};
        int rc = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_STATUS,
                                 USB_DIR_IN | USB_RT_HUB, 0, 0, &status, 4, USB_CTRL_GET_TIMEOUT);
        if (rc == 4)
            for (unsigned int i = 0; i < 2; ++i)
                if (le16_to_cpu(status.wHubChange) & BIT(i))
                    usb_control_msg(dev, usb_sndctrlpipe(dev, 0), USB_REQ_CLEAR_FEATURE,
                                    USB_RT_HUB, i, 0, NULL, 0, USB_CTRL_SET_TIMEOUT);
    }
    for (int n = 1; n <= dev->maxchild; ++n) {
        if (__atomic_load_n(&hub->disconnected, __ATOMIC_ACQUIRE)) return;
        if (hub->event_bits & BIT(n)) port_event(hub, &hub->ports[n - 1]);
    }
    if (!__atomic_load_n(&hub->disconnected, __ATOMIC_ACQUIRE)) {
        int rc = usb_submit_urb(hub->urb, GFP_KERNEL);
        if (rc && rc != -ESHUTDOWN && rc != -ENODEV && rc != -EPERM)
            pr_warn("[usb] %s hub status submission failed (%d)\n", dev_name(&dev->dev), rc);
    }
}

static void hub_irq(struct urb *urb)
{
    struct usb_hub *hub = urb->context;
    if (urb->status == -ENOENT || urb->status == -ECONNRESET || urb->status == -ESHUTDOWN ||
        urb->status == -ENODEV || __atomic_load_n(&hub->disconnected, __ATOMIC_ACQUIRE)) return;
    hub->event_bits = 0;
    if (!urb->status)
        for (unsigned int i = 0; i < urb->actual_length && i < sizeof(hub->buffer); ++i)
            hub->event_bits |= (unsigned long)hub->buffer[i] << (8 * i);
    queue_delayed_work(system_long_wq, &hub->events, 0);
}

struct tt_request {
    struct usb_tt_clear clear;
    struct usb_device *dev;
};

static int clear_tt_buffer(struct usb_device *dev, u16 value, unsigned int port)
{
    return usb_control_msg(dev, usb_sndctrlpipe(dev, 0), HUB_CLEAR_TT_BUFFER, USB_RT_PORT,
                           value, port, NULL, 0, USB_CTRL_SET_TIMEOUT);
}

static void hub_tt_work(struct work_struct *work)
{
    struct usb_tt *tt = container_of(work, struct usb_tt, clear_work);
    for (;;) {
        unsigned long flags;
        spin_lock_irqsave(&tt->lock, flags);
        struct usb_tt_clear *clear = list_first_entry_or_null(&tt->clear_list, struct usb_tt_clear,
                                                               clear_list);
        if (clear) list_del(&clear->clear_list);
        spin_unlock_irqrestore(&tt->lock, flags);
        if (!clear) break;
        struct tt_request *req = container_of(clear, struct tt_request, clear);
        if (tt->hub->state == USB_STATE_CONFIGURED) {
            if (usb_endpoint_xfer_control(&clear->ep->desc))
                clear_tt_buffer(tt->hub, clear->devinfo ^ BIT(15), clear->tt);
            int rc = clear_tt_buffer(tt->hub, clear->devinfo, clear->tt);
            if (rc < 0 && rc != -ENODEV)
                pr_warn("[usb] %s TT port %u recovery failed (%d)\n",
                        dev_name(&tt->hub->dev), clear->tt, rc);
        }
        if (clear->hcd->driver->clear_tt_buffer_complete)
            clear->hcd->driver->clear_tt_buffer_complete(clear->hcd, clear->ep);
        usb_put_dev(req->dev);
        kfree(req);
    }
}

/** @brief Schedule a split-transaction recovery without sending control traffic in IRQ context.
 * The device reference keeps the cached endpoint alive after the original URB returns.
 */
int usb_hub_clear_tt_buffer(struct urb *urb)
{
    struct usb_device *dev = urb->dev;
    struct usb_tt *tt = dev->tt;
    if (!tt || (!usb_pipecontrol(urb->pipe) && !usb_pipebulk(urb->pipe))) return -EINVAL;
    struct tt_request *req = kzalloc(sizeof(*req), GFP_ATOMIC);
    if (!req) return -ENOMEM;
    req->dev = usb_get_dev(dev);
    struct usb_tt_clear *clear = &req->clear;
    clear->ep = urb->ep;
    clear->hcd = bus_to_hcd(dev->bus);
    clear->tt = tt->multi ? dev->ttport : 1;
    clear->devinfo = usb_pipeendpoint(urb->pipe) | (dev->devaddr << 4) |
                     (usb_endpoint_type(&urb->ep->desc) << 11) |
                     (usb_urb_dir_in(urb) ? BIT(15) : 0);
    unsigned long flags;
    spin_lock_irqsave(&tt->lock, flags);
    list_add_tail(&clear->clear_list, &tt->clear_list);
    queue_work(system_long_wq, &tt->clear_work);
    spin_unlock_irqrestore(&tt->lock, flags);
    return 0;
}
EXPORT_SYMBOL_GPL(usb_hub_clear_tt_buffer);

static void hub_disconnect(struct usb_interface *intf)
{
    struct usb_hub *hub = usb_get_intfdata(intf);
    if (!hub) return;
    __atomic_store_n(&hub->disconnected, true, __ATOMIC_RELEASE);
    usb_poison_urb(hub->urb);
    cancel_delayed_work_sync(&hub->events);
    for (int i = 0; i < hub->hdev->maxchild; ++i)
        usb_disconnect(&hub->ports[i].child);
    cancel_work_sync(&hub->tt.clear_work);
    hub_tt_work(&hub->tt.clear_work);
    hub->hdev->maxchild = 0;
    usb_set_intfdata(intf, NULL);
    usb_free_urb(hub->urb);
    kfree(hub);
}

static int hub_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
    (void)id;
    struct usb_device *dev = interface_to_usbdev(intf);
    struct usb_hcd *hcd = bus_to_hcd(dev->bus);
    struct usb_host_interface *alt = intf->cur_altsetting;
    if (!hcd->driver->hub_control || dev->level >= 6 ||
        alt->desc.bNumEndpoints != 1 || !usb_endpoint_is_int_in(&alt->endpoint[0].desc))
        return -ENODEV;
    struct usb_endpoint_descriptor *ep = &alt->endpoint[0].desc;
    struct usb_hub_descriptor desc = {0};
    bool ss = dev->speed >= USB_SPEED_SUPER;
    u8 type = ss ? USB_DT_SS_HUB : USB_DT_HUB;
    int ret = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), USB_REQ_GET_DESCRIPTOR,
                              USB_DIR_IN | USB_RT_HUB, type << 8, 0, &desc,
                              ss ? USB_DT_SS_HUB_SIZE : sizeof(desc), USB_CTRL_GET_TIMEOUT);
    if (ret < 0) return ret;
    if (ret < USB_DT_HUB_NONVAR_SIZE || desc.bDescriptorType != type || !desc.bNbrPorts ||
        desc.bNbrPorts > (ss ? USB_SS_MAXPORTS : USB_MAXCHILDREN) ||
        usb_endpoint_maxp(ep) < 1 + desc.bNbrPorts / 8) return -EINVAL;
    struct usb_hub *hub = kzalloc(sizeof(*hub) + desc.bNbrPorts * sizeof(*hub->ports), GFP_KERNEL);
    if (!hub) return -ENOMEM;
    hub->urb = usb_alloc_urb(0, GFP_KERNEL);
    if (!hub->urb) { kfree(hub); return -ENOMEM; }
    hub->hdev = dev;
    dev->maxchild = desc.bNbrPorts;
    hub->tt.hub = dev;
    if (dev->speed == USB_SPEED_HIGH && dev->descriptor.bDeviceProtocol == USB_HUB_PR_HS_MULTI_TT &&
        !usb_set_interface(dev, alt->desc.bInterfaceNumber, 1)) {
        hub->tt.multi = 1;
        alt = intf->cur_altsetting;
        if (alt->desc.bNumEndpoints != 1 || !usb_endpoint_is_int_in(&alt->endpoint[0].desc)) {
            usb_free_urb(hub->urb);
            dev->maxchild = 0;
            kfree(hub);
            return -EINVAL;
        }
        ep = &alt->endpoint[0].desc;
    }
    hub->tt.think_time = 666 * (1 + ((le16_to_cpu(desc.wHubCharacteristics) & HUB_CHAR_TTTT) >> 5));
    spin_lock_init(&hub->tt.lock);
    INIT_LIST_HEAD(&hub->tt.clear_list);
    INIT_WORK(&hub->tt.clear_work, hub_tt_work);
    INIT_DELAYED_WORK(&hub->events, hub_event);
    usb_set_intfdata(intf, hub);
    if (dev->parent && hcd->driver->update_hub_device) {
        ret = hcd->driver->update_hub_device(hcd, dev, &hub->tt, GFP_KERNEL);
        if (ret) goto fail;
    }
    if (dev->parent && ss) {
        ret = usb_control_msg(dev, usb_sndctrlpipe(dev, 0), HUB_SET_DEPTH, USB_RT_HUB,
                              dev->level - 1, 0, NULL, 0, USB_CTRL_SET_TIMEOUT);
        if (ret < 0) goto fail;
    }
    for (int n = 1; n <= dev->maxchild; ++n) {
        hub->ports[n - 1].portnum = n;
        hub->event_bits |= BIT(n);
        ret = port_feature(dev, n, USB_REQ_SET_FEATURE, USB_PORT_FEAT_POWER);
        if (ret < 0) goto fail;
    }
    unsigned int delay = desc.bPwrOn2PwrGood * 2u;
    if (dev->parent && delay < 100) delay = 100;
    usb_fill_int_urb(hub->urb, dev, usb_rcvintpipe(dev, usb_endpoint_num(ep)),
                     hub->buffer, 1 + dev->maxchild / 8, hub_irq, hub, ep->bInterval);
    queue_delayed_work(system_long_wq, &hub->events, msecs_to_jiffies(delay));
    return 0;
fail:
    hub_disconnect(intf);
    return ret;
}

static const struct usb_device_id hub_id_table[] = {
    { .match_flags = USB_DEVICE_ID_MATCH_INT_CLASS, .bInterfaceClass = USB_CLASS_HUB },
    { }
};
static struct usb_driver hub_driver = {
    .name = "hub", .id_table = hub_id_table, .probe = hub_probe, .disconnect = hub_disconnect,
};
int usb_hub_init(void) { return usb_register(&hub_driver); }
void usb_hub_cleanup(void) { usb_deregister(&hub_driver); }
