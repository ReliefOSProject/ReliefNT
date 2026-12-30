/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/usb/hcd.h>
#include "usb.h"
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/sprintf.h>

static int choose_devnum(struct usb_device *udev)
{
    struct usb_bus *bus = udev->bus;
    mutex_lock(&bus->devnum_next_mutex);
    for (unsigned int i = 0; i < 126; ++i) {
        int n = bus->devnum_next;
        bus->devnum_next = n < 127 ? n + 1 : 2;
        if (!test_and_set_bit(n, bus->devmap)) {
            udev->devnum = n;
            break;
        }
    }
    mutex_unlock(&bus->devnum_next_mutex);
    return udev->devnum < 0 ? -ENOSPC : 0;
}

void release_devnum(struct usb_device *udev)
{
    if (udev->devnum > 1) clear_bit(udev->devnum, udev->bus->devmap);
    udev->devnum = -1;
}

static void usb_release_dev(struct device *dev)
{
    struct usb_device *udev = to_usb_device(dev);
    struct usb_hcd *hcd = bus_to_hcd(udev->bus);
    release_devnum(udev);
    usb_destroy_configuration(udev);
    usb_put_dev(udev->parent);
    usb_put_hcd(hcd);
    kfree(udev);
}

const struct device_type usb_device_type = {
    .name = "usb_device", .release = usb_release_dev,
};

static int __init usb_init(void)
{
    int ret = bus_register(&usb_bus_type);
    if (ret) return ret;
    ret = usb_major_init();
    if (ret) goto unregister_bus;
    ret = class_register(&usbmisc_class);
    if (!ret) {
        ret = usb_hub_init();
        if (!ret) return 0;
        class_unregister(&usbmisc_class);
    }
    usb_major_cleanup();
unregister_bus:
    bus_unregister(&usb_bus_type);
    return ret;
}
subsys_initcall(usb_init);

static void __exit usb_exit(void)
{
    usb_hub_cleanup();
    class_unregister(&usbmisc_class);
    usb_major_cleanup();
    bus_unregister(&usb_bus_type);
}
module_exit(usb_exit);

/** @brief Allocate an addressable USB device and its default control endpoint.
 * @param parent Upstream hub or NULL for a root hub. @param bus Owning bus.
 * @param port One-based port number, zero at the root.
 * @return Device with one reference or NULL. The caller publishes it separately.
 */
struct usb_device *usb_alloc_dev(struct usb_device *parent, struct usb_bus *bus, unsigned int port)
{
    if (!bus || (parent && (!port || parent->bus != bus || parent->level >= 6))) return NULL;
    struct usb_device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev) return NULL;
    struct usb_hcd *hcd = usb_get_hcd(bus_to_hcd(bus));
    if (!hcd) { kfree(dev); return NULL; }
    device_initialize(&dev->dev);
    dev->dev.bus = &usb_bus_type;
    dev->dev.parent = parent ? &parent->dev : bus->controller;
    dev->dev.type = &usb_device_type;
    dev->bus = bus;
    dev->parent = parent;
    dev->portnum = port;
    dev->level = parent ? parent->level + 1 : 0;
    dev->state = USB_STATE_ATTACHED;
    dev->speed = USB_SPEED_UNKNOWN;
    dev->devnum = -1;
    dev->authorized = dev->can_submit = 1;
    dev->rx_lanes = dev->tx_lanes = 1;
    dev->ep0.desc.bDescriptorType = USB_DT_ENDPOINT;
    dev->ep0.desc.bLength = USB_DT_ENDPOINT_SIZE;
    dev->ep0.desc.bmAttributes = USB_ENDPOINT_XFER_CONTROL;
    dev->ep0.enabled = 1;
    INIT_LIST_HEAD(&dev->ep0.urb_list);
    dev->ep_in[0] = dev->ep_out[0] = &dev->ep0;
    int ret;
    if (!parent) {
        dev->devpath[0] = '0';
        ret = dev_set_name(&dev->dev, "usb%d", bus->busnum);
    } else {
        if (parent->level) {
            dev->route = parent->route | ((port < 15 ? port : 15u) << (4 * (parent->level - 1)));
            snprintf(dev->devpath, sizeof(dev->devpath), "%s.%u", parent->devpath, port);
        } else {
            snprintf(dev->devpath, sizeof(dev->devpath), "%u", port);
        }
        ret = dev_set_name(&dev->dev, "%d-%s", bus->busnum, dev->devpath);
        if (!ret) ret = choose_devnum(dev);
        if (!ret && hcd->driver->alloc_dev && !hcd->driver->alloc_dev(hcd, dev)) ret = -ENOMEM;
    }
    if (ret) {
        dev->parent = NULL;
        usb_put_dev(dev);
        return NULL;
    }
    usb_get_dev(parent);
    return dev;
}
EXPORT_SYMBOL_GPL(usb_alloc_dev);

struct usb_device *usb_get_dev(struct usb_device *dev)
{
    return dev && get_device(&dev->dev) ? dev : NULL;
}
EXPORT_SYMBOL_GPL(usb_get_dev);
void usb_put_dev(struct usb_device *dev)
{
    if (dev) put_device(&dev->dev);
}
EXPORT_SYMBOL_GPL(usb_put_dev);

void usb_set_device_state(struct usb_device *dev, enum usb_device_state state)
{
    enum usb_device_state old = __atomic_load_n(&dev->state, __ATOMIC_ACQUIRE);
    while (old != USB_STATE_NOTATTACHED &&
           !__atomic_compare_exchange_n(&dev->state, &old, state, false,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { }
}
EXPORT_SYMBOL_GPL(usb_set_device_state);

void *usb_alloc_coherent(struct usb_device *dev, size_t size, gfp_t flags, dma_addr_t *dma)
{
    if (!dev || !dev->bus || !size || !dma) return NULL;
    if (hcd_uses_dma(bus_to_hcd(dev->bus)))
        return dma_alloc_coherent(dev->bus->sysdev, size, dma, flags);
    *dma = DMA_MAPPING_ERROR;
    return kmalloc(size, flags);
}
EXPORT_SYMBOL_GPL(usb_alloc_coherent);

void usb_free_coherent(struct usb_device *dev, size_t size, void *addr, dma_addr_t dma)
{
    if (!dev || !dev->bus || !addr) return;
    if (hcd_uses_dma(bus_to_hcd(dev->bus)))
        dma_free_coherent(dev->bus->sysdev, size, addr, dma);
    else kfree(addr);
}
EXPORT_SYMBOL_GPL(usb_free_coherent);

int __usb_get_extra_descriptor(char *buf, unsigned int size, unsigned char type, void **ptr, size_t min)
{
    while (size >= sizeof(struct usb_descriptor_header)) {
        struct usb_descriptor_header *d = (struct usb_descriptor_header *)buf;
        if (d->bLength < sizeof(*d) || d->bLength > size)
            break;
        if (d->bDescriptorType == type && d->bLength >= min) {
            *ptr = d;
            return 0;
        }
        size -= d->bLength;
        buf += d->bLength;
    }
    return -1;
}
EXPORT_SYMBOL_GPL(__usb_get_extra_descriptor);
