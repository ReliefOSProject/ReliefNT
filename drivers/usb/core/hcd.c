/* SPDX-License-Identifier: Apache-2.0 */
#include "usb.h"
#include <linux/string.h>
#include <linux/idr.h>
#include <linux/errno.h>
#include <linux/printk.h>

static DEFINE_SPINLOCK(hcd_root_hub_lock);
static DEFINE_IDR(usb_bus_idr);
static DEFINE_MUTEX(usb_bus_idr_lock);

static void rh_timer_func(struct timer_list *timer)
{
    struct usb_hcd *hcd = from_timer(hcd, timer, rh_timer);
    usb_hcd_poll_rh_status(hcd);
}

/** @brief Allocate a host and the aligned storage declared by its HC driver.
 * @param driver Host methods. @param dev Physical controller device.
 * @param bus_name Stable name borrowed for the controller lifetime.
 * @param primary Primary HCD of a shared controller or NULL.
 * @return Referenced, unpublished host, or NULL.
 */
struct usb_hcd *usb_create_shared_hcd(const struct hc_driver *driver, struct device *dev,
                                      const char *bus_name, struct usb_hcd *primary)
{
    if (!driver || !dev || !bus_name || driver->hcd_priv_size > SIZE_MAX - sizeof(struct usb_hcd))
        return NULL;
    if (primary && (primary->shared_hcd || primary->self.controller != dev)) return NULL;
    struct usb_hcd *hcd = kzalloc(sizeof(*hcd) + driver->hcd_priv_size, GFP_KERNEL);
    if (!hcd) return NULL;
    kref_init(&hcd->kref);
    hcd->self.controller = get_device(dev);
    if (!hcd->self.controller) {
        kfree(hcd);
        return NULL;
    }
    hcd->self.sysdev = dev;
    hcd->self.bus_name = bus_name;
    hcd->self.busnum = -1;
    hcd->self.devnum_next = 1;
    mutex_init(&hcd->self.devnum_next_mutex);
    hcd->driver = driver;
    hcd->product_desc = driver->product_desc ? driver->product_desc : "USB Host Controller";
    hcd->speed = driver->flags & HCD_MASK;
    if (primary) {
        hcd->address0_mutex = primary->address0_mutex;
        hcd->bandwidth_mutex = primary->bandwidth_mutex;
        primary->shared_hcd = hcd;
        primary->primary_hcd = primary;
        hcd->shared_hcd = hcd->primary_hcd = usb_get_hcd(primary);
    } else {
        hcd->address0_mutex = kmalloc(sizeof(struct mutex), GFP_KERNEL);
        hcd->bandwidth_mutex = kmalloc(sizeof(struct mutex), GFP_KERNEL);
        if (!hcd->address0_mutex || !hcd->bandwidth_mutex) {
            kfree(hcd->address0_mutex);
            kfree(hcd->bandwidth_mutex);
            put_device(hcd->self.controller);
            kfree(hcd);
            return NULL;
        }
        mutex_init(hcd->address0_mutex);
        mutex_init(hcd->bandwidth_mutex);
        dev_set_drvdata(dev, hcd);
    }
    timer_setup(&hcd->rh_timer, rh_timer_func, 0);
    return hcd;
}
EXPORT_SYMBOL_GPL(usb_create_shared_hcd);

struct usb_hcd *usb_create_hcd(const struct hc_driver *driver, struct device *dev, const char *name)
{
    return usb_create_shared_hcd(driver, dev, name, NULL);
}
EXPORT_SYMBOL_GPL(usb_create_hcd);

int usb_hcd_is_primary_hcd(struct usb_hcd *hcd)
{
    return !hcd->primary_hcd || hcd->primary_hcd == hcd;
}
EXPORT_SYMBOL_GPL(usb_hcd_is_primary_hcd);

static void hcd_release(struct kref *ref)
{
    struct usb_hcd *hcd = container_of(ref, struct usb_hcd, kref);
    struct device *dev = hcd->self.controller;
    if (dev_get_drvdata(dev) == hcd) dev_set_drvdata(dev, NULL);
    if (!usb_hcd_is_primary_hcd(hcd)) {
        hcd->primary_hcd->shared_hcd = NULL;
        hcd->primary_hcd->primary_hcd = NULL;
        usb_put_hcd(hcd->shared_hcd);
    } else {
        mutex_destroy(hcd->address0_mutex);
        mutex_destroy(hcd->bandwidth_mutex);
        kfree(hcd->address0_mutex);
        kfree(hcd->bandwidth_mutex);
    }
    mutex_destroy(&hcd->self.devnum_next_mutex);
    put_device(dev);
    kfree(hcd);
}

struct usb_hcd *usb_get_hcd(struct usb_hcd *hcd)
{
    return hcd && kref_get_unless_zero(&hcd->kref) ? hcd : NULL;
}
EXPORT_SYMBOL_GPL(usb_get_hcd);

void usb_put_hcd(struct usb_hcd *hcd)
{
    if (hcd) kref_put(&hcd->kref, hcd_release);
}
EXPORT_SYMBOL_GPL(usb_put_hcd);

void usb_hc_died(struct usb_hcd *hcd)
{
    set_bit(HCD_FLAG_DEAD, &hcd->flags);
    clear_bit(HCD_FLAG_RH_RUNNING, &hcd->flags);
    if (hcd->self.root_hub)
        usb_set_device_state(hcd->self.root_hub, USB_STATE_NOTATTACHED);
}
EXPORT_SYMBOL_GPL(usb_hc_died);

irqreturn_t usb_hcd_irq(int irq, void *data)
{
    (void)irq;
    struct usb_hcd *hcd = data;
    if (!HCD_HW_ACCESSIBLE(hcd) || HCD_DEAD(hcd) || !hcd->driver->irq) return IRQ_NONE;
    return hcd->driver->irq(hcd);
}
EXPORT_SYMBOL_GPL(usb_hcd_irq);

/** @brief Poll a root hub's interrupt endpoint in IRQ context.
 * @param hcd Host whose controller and root device are still live.
 */
void usb_hcd_poll_rh_status(struct usb_hcd *hcd)
{
    if (!HCD_RH_RUNNING(hcd) || !hcd->driver->hub_status_data) return;
    char bitmap[32] = {0};
    int length = hcd->driver->hub_status_data(hcd, bitmap);
    if (length > 0) {
        unsigned long flags;
        spin_lock_irqsave(&hcd_root_hub_lock, flags);
        struct urb *urb = hcd->status_urb;
        int status = 0;
        if (!urb) {
            set_bit(HCD_FLAG_POLL_PENDING, &hcd->flags);
        } else {
            hcd->status_urb = NULL;
            clear_bit(HCD_FLAG_POLL_PENDING, &hcd->flags);
            if ((unsigned int)length > sizeof(bitmap) ||
                (unsigned int)length > urb->transfer_buffer_length) status = -EOVERFLOW;
            else {
                memcpy(urb->transfer_buffer, bitmap, length);
                urb->actual_length = length;
            }
            usb_hcd_unlink_urb_from_ep(hcd, urb);
        }
        spin_unlock_irqrestore(&hcd_root_hub_lock, flags);
        if (urb) usb_hcd_giveback_urb(hcd, urb, status);
    }
    if (HCD_POLL_RH(hcd) && HCD_RH_RUNNING(hcd))
        mod_timer(&hcd->rh_timer, jiffies + 1);
}
EXPORT_SYMBOL_GPL(usb_hcd_poll_rh_status);

static int register_bus(struct usb_bus *bus)
{
    mutex_lock(&usb_bus_idr_lock);
    int rc = idr_alloc(&usb_bus_idr, bus, 1, 64, GFP_KERNEL);
    if (rc >= 0) {
        bus->busnum = rc;
        rc = 0;
    }
    mutex_unlock(&usb_bus_idr_lock);
    return rc;
}

static void deregister_bus(struct usb_bus *bus)
{
    mutex_lock(&usb_bus_idr_lock);
    idr_remove(&usb_bus_idr, bus->busnum);
    bus->busnum = -1;
    mutex_unlock(&usb_bus_idr_lock);
}

/** @brief Start a host controller, then make its root hub visible to the device model.
 * @param hcd Unpublished host. @param irq Interrupt number or zero for polling.
 * @param flags IRQ trigger/sharing flags. @return Zero on success, negative errno on failure.
 */
int usb_add_hcd(struct usb_hcd *hcd, unsigned int irq, unsigned long flags)
{
    if (!hcd || !hcd->driver->start || !hcd->driver->stop) return -EINVAL;
    struct usb_bus *bus = &hcd->self;
    if (bus->busnum >= 0) return -EBUSY;
    int rc = register_bus(bus);
    if (rc) return rc;
    struct usb_device *rh = usb_alloc_dev(NULL, bus, 0);
    if (!rh) { rc = -ENOMEM; goto remove_bus; }
    bus->root_hub = rh;
    hcd->flags = BIT(HCD_FLAG_HW_ACCESSIBLE) | BIT(HCD_FLAG_INTF_AUTHORIZED);
    timer_setup(&hcd->rh_timer, rh_timer_func, 0);
    if (hcd->driver->reset && (rc = hcd->driver->reset(hcd))) goto put_hub;
    switch (hcd->speed) {
    case HCD_USB11: rh->speed = USB_SPEED_FULL; break;
    case HCD_USB2: rh->speed = USB_SPEED_HIGH; break;
    case HCD_USB3: rh->speed = USB_SPEED_SUPER; break;
    case HCD_USB31:
    case HCD_USB32: rh->speed = USB_SPEED_SUPER_PLUS; break;
    default: rc = -EINVAL; goto put_hub;
    }
    rh->devnum = 1;
    bus->devnum_next = 2;
    set_bit(1, bus->devmap);
    rh->ep0.desc.wMaxPacketSize = cpu_to_le16(rh->speed >= USB_SPEED_SUPER ? 512 : 64);
    rh->descriptor = (struct usb_device_descriptor) {
        .bLength = USB_DT_DEVICE_SIZE, .bDescriptorType = USB_DT_DEVICE,
        .bDeviceClass = USB_CLASS_HUB, .bNumConfigurations = 1,
        .bDeviceProtocol = rh->speed >= USB_SPEED_SUPER ? USB_HUB_PR_SS :
                            hcd->has_tt ? USB_HUB_PR_HS_SINGLE_TT : USB_HUB_PR_HS_NO_TT,
        .bMaxPacketSize0 = rh->speed >= USB_SPEED_SUPER ? 9 : 64,
        .bcdUSB = cpu_to_le16(rh->speed == USB_SPEED_SUPER_PLUS ? 0x0310 :
                              rh->speed >= USB_SPEED_SUPER ? 0x0300 :
                              rh->speed == USB_SPEED_HIGH ? 0x0200 : 0x0110),
        .idVendor = cpu_to_le16(0x1d6b),
        .idProduct = cpu_to_le16(rh->speed >= USB_SPEED_SUPER ? 3 : rh->speed == USB_SPEED_HIGH ? 2 : 1),
    };
    usb_set_device_state(rh, USB_STATE_ADDRESS);
    if (irq && hcd->driver->irq && usb_hcd_is_primary_hcd(hcd)) {
        rc = request_irq(irq, usb_hcd_irq, flags, hcd->driver->description, hcd);
        if (rc) goto put_hub;
        hcd->irq = irq;
    }
    set_bit(HCD_FLAG_RH_RUNNING, &hcd->flags);
    rc = hcd->driver->start(hcd);
    if (rc) goto free_irq;
    hcd->state = HC_STATE_RUNNING;
    rh->bus_mA = hcd->power_budget ? hcd->power_budget :
                 rh->speed >= USB_SPEED_SUPER ? 900 : 500;
    rh->bus->bus_mA = rh->bus_mA;
    rc = usb_new_device(rh);
    if (rc) goto stop;
    hcd->rh_registered = 1;
    usb_set_device_state(rh, USB_STATE_CONFIGURED);
    if (HCD_POLL_RH(hcd)) mod_timer(&hcd->rh_timer, jiffies + 1);
    return 0;
stop:
    hcd->driver->stop(hcd);
free_irq:
    if (hcd->irq) free_irq(hcd->irq, hcd);
    hcd->irq = 0;
put_hub:
    timer_shutdown_sync(&hcd->rh_timer);
    hcd->flags = 0;
    hcd->state = HC_STATE_HALT;
    clear_bit(1, bus->devmap);
    bus->root_hub = NULL;
    usb_put_dev(rh);
remove_bus:
    deregister_bus(bus);
    return rc;
}
EXPORT_SYMBOL_GPL(usb_add_hcd);

/** @brief Close root-hub polling and quiesce the host before releasing its bus number. */
void usb_remove_hcd(struct usb_hcd *hcd)
{
    if (!hcd || !hcd->rh_registered) return;
    struct usb_bus *bus = &hcd->self;
    hcd->state = HC_STATE_QUIESCING;
    clear_bit(HCD_FLAG_RH_RUNNING, &hcd->flags);
    timer_shutdown_sync(&hcd->rh_timer);
    hcd->rh_registered = 0;
    usb_set_device_state(bus->root_hub, USB_STATE_NOTATTACHED);
    usb_disable_device(bus->root_hub, 0);
    hcd->driver->stop(hcd);
    device_del(&bus->root_hub->dev);
    if (hcd->irq) free_irq(hcd->irq, hcd);
    hcd->irq = 0;
    clear_bit(HCD_FLAG_HW_ACCESSIBLE, &hcd->flags);
    hcd->state = HC_STATE_HALT;
    usb_put_dev(bus->root_hub);
    bus->root_hub = NULL;
    clear_bit(1, bus->devmap);
    deregister_bus(bus);
}
EXPORT_SYMBOL_GPL(usb_remove_hcd);

void usb_hcd_reset_endpoint(struct usb_device *udev, struct usb_host_endpoint *ep)
{
    if (!ep) return;
    struct usb_hcd *hcd = bus_to_hcd(udev->bus);
    if (udev->parent && hcd->driver->endpoint_reset) {
        hcd->driver->endpoint_reset(hcd, ep);
    } else {
        unsigned int number = usb_endpoint_num(&ep->desc);
        usb_settoggle(udev, number, usb_endpoint_dir_out(&ep->desc), 0);
        if (usb_endpoint_xfer_control(&ep->desc)) usb_settoggle(udev, number, 0, 0);
    }
}

void usb_hcd_disable_endpoint(struct usb_device *udev, struct usb_host_endpoint *ep)
{
    struct usb_hcd *hcd = bus_to_hcd(udev->bus);
    if (ep && udev->parent && hcd->driver->endpoint_disable)
        hcd->driver->endpoint_disable(hcd, ep);
}

static int change_endpoints(struct usb_hcd *hcd, struct usb_device *udev,
                            struct usb_host_interface *alt, bool add)
{
    if (!alt) return 0;
    for (unsigned int i = 0; i < alt->desc.bNumEndpoints; ++i) {
        struct usb_host_endpoint *ep = &alt->endpoint[i];
        int rc = add ? hcd->driver->add_endpoint(hcd, udev, ep) :
                       hcd->driver->drop_endpoint(hcd, udev, ep);
        if (rc) return rc;
    }
    return 0;
}

/** @brief Stage a complete schedule change and commit it once per device.
 * A rejected schedule leaves the previously active endpoints intact.
 */
int usb_hcd_alloc_bandwidth(struct usb_device *udev, struct usb_host_config *new_config,
                            struct usb_host_interface *old_alt, struct usb_host_interface *new_alt)
{
    struct usb_hcd *hcd = bus_to_hcd(udev->bus);
    const struct hc_driver *drv = hcd->driver;
    if (!udev->parent || !drv->check_bandwidth) return 0;
    if (!drv->add_endpoint || !drv->drop_endpoint || !drv->reset_bandwidth) return -EINVAL;
    int rc = 0;
    mutex_lock(hcd->bandwidth_mutex);
    if (old_alt || new_alt) {
        rc = change_endpoints(hcd, udev, old_alt, false);
        if (!rc) rc = change_endpoints(hcd, udev, new_alt, true);
    } else {
        struct usb_host_config *old = udev->actconfig;
        for (unsigned int i = 0; old && i < old->desc.bNumInterfaces && !rc; ++i)
            rc = change_endpoints(hcd, udev, old->interface[i]->cur_altsetting, false);
        for (unsigned int i = 0; new_config && i < new_config->desc.bNumInterfaces && !rc; ++i) {
            struct usb_interface_cache *cache = new_config->intf_cache[i];
            struct usb_host_interface *alt = cache->altsetting;
            for (unsigned int j = 0; j < cache->num_altsetting; ++j)
                if (!cache->altsetting[j].desc.bAlternateSetting) alt = &cache->altsetting[j];
            rc = change_endpoints(hcd, udev, alt, true);
        }
    }
    if (!rc) rc = drv->check_bandwidth(hcd, udev);
    if (rc) drv->reset_bandwidth(hcd, udev);
    mutex_unlock(hcd->bandwidth_mutex);
    return rc;
}

static unsigned int rh_config_descriptor(struct usb_device *rh, u8 *buf)
{
    unsigned int len = USB_DT_CONFIG_SIZE + USB_DT_INTERFACE_SIZE + USB_DT_ENDPOINT_SIZE;
    unsigned int packet = 1 + rh->maxchild / 8;
    bool superspeed = rh->speed >= USB_SPEED_SUPER;
    if (superspeed) len += USB_DT_SS_EP_COMP_SIZE;
    struct usb_config_descriptor config = {
        .bLength = USB_DT_CONFIG_SIZE, .bDescriptorType = USB_DT_CONFIG,
        .wTotalLength = cpu_to_le16(len), .bNumInterfaces = 1, .bConfigurationValue = 1,
        .bmAttributes = USB_CONFIG_ATT_ONE | USB_CONFIG_ATT_SELFPOWER,
    };
    struct usb_interface_descriptor intf = {
        .bLength = USB_DT_INTERFACE_SIZE, .bDescriptorType = USB_DT_INTERFACE,
        .bNumEndpoints = 1, .bInterfaceClass = USB_CLASS_HUB,
    };
    struct usb_endpoint_descriptor ep = {
        .bLength = USB_DT_ENDPOINT_SIZE, .bDescriptorType = USB_DT_ENDPOINT,
        .bEndpointAddress = USB_DIR_IN | 1, .bmAttributes = USB_ENDPOINT_XFER_INT,
        .wMaxPacketSize = cpu_to_le16(packet), .bInterval = rh->speed >= USB_SPEED_HIGH ? 12 : 255,
    };
    memcpy(buf, &config, USB_DT_CONFIG_SIZE);
    memcpy(buf + USB_DT_CONFIG_SIZE, &intf, USB_DT_INTERFACE_SIZE);
    memcpy(buf + USB_DT_CONFIG_SIZE + USB_DT_INTERFACE_SIZE, &ep, USB_DT_ENDPOINT_SIZE);
    if (superspeed) {
        struct usb_ss_ep_comp_descriptor comp = {
            .bLength = USB_DT_SS_EP_COMP_SIZE, .bDescriptorType = USB_DT_SS_ENDPOINT_COMP,
            .wBytesPerInterval = cpu_to_le16(packet),
        };
        memcpy(buf + len - USB_DT_SS_EP_COMP_SIZE, &comp, USB_DT_SS_EP_COMP_SIZE);
    }
    return len;
}

/* Root-hub requests never reach a physical endpoint. Keep the temporary
 * descriptor separate from the caller's possibly short control buffer. */
static int rh_call_control(struct usb_hcd *hcd, struct urb *urb)
{
    struct usb_device *rh = hcd->self.root_hub;
    const struct usb_ctrlrequest *req = (void *)urb->setup_packet;
    u16 value = le16_to_cpu(req->wValue), index = le16_to_cpu(req->wIndex);
    unsigned int size = le16_to_cpu(req->wLength);
    u8 buf[128] = {0};
    unsigned int n = 0;
    if ((req->bRequestType & USB_TYPE_MASK) == USB_TYPE_CLASS) {
        if (!hcd->driver->hub_control) return -EPIPE;
        u16 command = (req->bRequestType << 8) | req->bRequest;
        if (size > sizeof(buf)) size = sizeof(buf);
        int rc = hcd->driver->hub_control(hcd, command, value, index, (char *)buf, size);
        if (rc < 0) return rc;
        if (command == GetHubDescriptor) n = buf[0];
        else if (command == GetPortStatus || command == GetHubStatus) n = rc ? (unsigned int)rc : 4;
    } else if ((req->bRequestType & USB_TYPE_MASK) == USB_TYPE_STANDARD) {
        switch (req->bRequest) {
        case USB_REQ_GET_DESCRIPTOR:
            if (value == USB_DT_DEVICE << 8) {
                n = USB_DT_DEVICE_SIZE;
                memcpy(buf, &rh->descriptor, n);
            } else if (value == USB_DT_CONFIG << 8) n = rh_config_descriptor(rh, buf);
            else return -EPIPE;
            break;
        case USB_REQ_GET_STATUS:
            if ((req->bRequestType & USB_RECIP_MASK) == USB_RECIP_DEVICE)
                buf[0] = BIT(USB_DEVICE_SELF_POWERED);
            n = 2;
            break;
        case USB_REQ_GET_CONFIGURATION:
            buf[0] = !!rh->actconfig;
            n = 1;
            break;
        case USB_REQ_GET_INTERFACE: n = 1; break;
        case USB_REQ_SET_CONFIGURATION: if (value > 1) return -EPIPE; break;
        case USB_REQ_SET_INTERFACE: if (index || value) return -EPIPE; break;
        case USB_REQ_SET_ADDRESS: break;
        case USB_REQ_CLEAR_FEATURE:
            if (value != USB_ENDPOINT_HALT || index != (USB_DIR_IN | 1)) return -EPIPE;
            break;
        default: return -EPIPE;
        }
    } else return -EPIPE;
    if (n > size) n = size;
    if (n > sizeof(buf)) return -EOVERFLOW;
    if (n) memcpy(urb->transfer_buffer, buf, n);
    urb->actual_length = n;
    return 0;
}

int rh_urb_enqueue(struct usb_hcd *hcd, struct urb *urb)
{
    bool status = usb_pipeint(urb->pipe);
    if (!status && !usb_pipecontrol(urb->pipe)) return -EINVAL;
    if (status && urb->transfer_buffer_length < 1u + urb->dev->maxchild / 8) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&hcd_root_hub_lock, flags);
    int ret = status && hcd->status_urb ? -EBUSY : usb_hcd_link_urb_to_ep(hcd, urb);
    if (!ret) {
        urb->hcpriv = hcd;
        if (status) {
            hcd->status_urb = urb;
            if (HCD_POLL_PENDING(hcd) || !hcd->uses_new_polling)
                mod_timer(&hcd->rh_timer, jiffies + 1);
        }
    }
    spin_unlock_irqrestore(&hcd_root_hub_lock, flags);
    if (ret || status) return ret;
    int rc = rh_call_control(hcd, urb);
    usb_hcd_unlink_urb_from_ep(hcd, urb);
    usb_hcd_giveback_urb(hcd, urb, rc);
    return 0;
}

int rh_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status)
{
    unsigned long flags;
    spin_lock_irqsave(&hcd_root_hub_lock, flags);
    int rc = usb_hcd_check_unlink_urb(hcd, urb, status);
    bool giveback = !rc && hcd->status_urb == urb;
    if (giveback) {
        hcd->status_urb = NULL;
        usb_hcd_unlink_urb_from_ep(hcd, urb);
    }
    spin_unlock_irqrestore(&hcd_root_hub_lock, flags);
    if (giveback) usb_hcd_giveback_urb(hcd, urb, status);
    return rc;
}

void usb_hcd_unmap_urb_setup_for_dma(struct usb_hcd *hcd, struct urb *urb)
{
    if (urb->transfer_flags & URB_SETUP_MAP_SINGLE) {
        dma_unmap_single(hcd->self.sysdev, urb->setup_dma, sizeof(struct usb_ctrlrequest),
                         DMA_TO_DEVICE);
        urb->transfer_flags &= ~URB_SETUP_MAP_SINGLE;
    }
}
EXPORT_SYMBOL_GPL(usb_hcd_unmap_urb_setup_for_dma);

void usb_hcd_unmap_urb_for_dma(struct usb_hcd *hcd, struct urb *urb)
{
    struct device *dev = hcd->self.sysdev;
    enum dma_data_direction dir = usb_urb_dir_in(urb) ? DMA_FROM_DEVICE : DMA_TO_DEVICE;
    size_t length = urb->transfer_buffer_length;
    usb_hcd_unmap_urb_setup_for_dma(hcd, urb);
    if (urb->transfer_flags & URB_DMA_MAP_SG) {
        dma_unmap_sg(dev, urb->sg, urb->num_sgs, dir);
        urb->num_mapped_sgs = 0;
    } else if (urb->transfer_flags & URB_DMA_MAP_SINGLE) {
        dma_unmap_single(dev, urb->transfer_dma, length, dir);
    } else if (urb->transfer_flags & URB_MAP_LOCAL) {
        u8 *local = urb->transfer_buffer;
        memcpy(&urb->transfer_buffer, local + length, sizeof(void *));
        if (dir == DMA_FROM_DEVICE && urb->actual_length <= length)
            memcpy(urb->transfer_buffer, local, urb->actual_length);
        usb_free_coherent(urb->dev, length + sizeof(void *), local, urb->transfer_dma);
    }
    urb->transfer_flags &= ~(URB_DMA_MAP_SINGLE | URB_DMA_MAP_SG | URB_MAP_LOCAL |
                             URB_DMA_SG_COMBINED);
}
EXPORT_SYMBOL_GPL(usb_hcd_unmap_urb_for_dma);

/** @brief Map only HC-owned DMA ranges. Keep caller-supplied mappings intact
 * across enqueue, cancellation and completion callback resubmission.
 */
int usb_hcd_map_urb_for_dma(struct usb_hcd *hcd, struct urb *urb, gfp_t flags)
{
    if (!hcd_uses_dma(hcd)) return 0;
    struct device *dev = hcd->self.sysdev;
    if (usb_pipecontrol(urb->pipe)) {
        if (hcd->self.uses_pio_for_control) return 0;
        urb->setup_dma = dma_map_single(dev, urb->setup_packet, sizeof(struct usb_ctrlrequest),
                                         DMA_TO_DEVICE);
        if (dma_mapping_error(dev, urb->setup_dma)) return -EAGAIN;
        urb->transfer_flags |= URB_SETUP_MAP_SINGLE;
    }
    size_t length = urb->transfer_buffer_length;
    if (!length || (urb->transfer_flags & URB_NO_TRANSFER_DMA_MAP)) return 0;
    enum dma_data_direction dir = usb_urb_dir_in(urb) ? DMA_FROM_DEVICE : DMA_TO_DEVICE;
    int rc = -EAGAIN;
    if (urb->num_sgs) {
        if (urb->num_sgs < 0 || !urb->sg || (unsigned int)urb->num_sgs > hcd->self.sg_tablesize) {
            rc = -EINVAL;
            goto fail;
        }
        urb->num_mapped_sgs = dma_map_sg(dev, urb->sg, urb->num_sgs, dir);
        if (!urb->num_mapped_sgs) goto fail;
        urb->transfer_flags |= URB_DMA_MAP_SG;
        if (urb->num_mapped_sgs != urb->num_sgs) urb->transfer_flags |= URB_DMA_SG_COMBINED;
        return 0;
    }
    urb->transfer_dma = dma_map_single(dev, urb->transfer_buffer, length, dir);
    if (!dma_mapping_error(dev, urb->transfer_dma)) {
        urb->transfer_flags |= URB_DMA_MAP_SINGLE;
        return 0;
    }
    /* A fragmented buffer or a narrow DMA mask needs a contiguous copy.
     * Keep its CPU address beyond the byte range visible to hardware. */
    u8 *local = usb_alloc_coherent(urb->dev, length + sizeof(void *), flags, &urb->transfer_dma);
    if (!local) { rc = -ENOMEM; goto fail; }
    memcpy(local + length, &urb->transfer_buffer, sizeof(void *));
    if (dir == DMA_TO_DEVICE) memcpy(local, urb->transfer_buffer, length);
    urb->transfer_buffer = local;
    urb->transfer_flags |= URB_MAP_LOCAL;
    return 0;
fail:
    usb_hcd_unmap_urb_setup_for_dma(hcd, urb);
    return rc;
}
EXPORT_SYMBOL_GPL(usb_hcd_map_urb_for_dma);
