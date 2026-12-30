/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/usb.h>
#include <linux/errno.h>

static bool usb_match_device(struct usb_device *udev, const struct usb_device_id *id)
{
    const struct usb_device_descriptor *desc = &udev->descriptor;
    u16 flags = id->match_flags;
    u16 revision = le16_to_cpu(desc->bcdDevice);
    if ((flags & USB_DEVICE_ID_MATCH_VENDOR) && le16_to_cpu(desc->idVendor) != id->idVendor) return false;
    if ((flags & USB_DEVICE_ID_MATCH_PRODUCT) && le16_to_cpu(desc->idProduct) != id->idProduct) return false;
    if ((flags & USB_DEVICE_ID_MATCH_DEV_LO) && revision < id->bcdDevice_lo) return false;
    if ((flags & USB_DEVICE_ID_MATCH_DEV_HI) && revision > id->bcdDevice_hi) return false;
    if ((flags & USB_DEVICE_ID_MATCH_DEV_CLASS) && desc->bDeviceClass != id->bDeviceClass) return false;
    if ((flags & USB_DEVICE_ID_MATCH_DEV_SUBCLASS) && desc->bDeviceSubClass != id->bDeviceSubClass) return false;
    if ((flags & USB_DEVICE_ID_MATCH_DEV_PROTOCOL) && desc->bDeviceProtocol != id->bDeviceProtocol) return false;
    return true;
}

/** @brief Compare an interface and its device against one driver ID.
 * @return One for a match, zero otherwise. Only the active alternate is examined.
 */
int usb_match_one_id(struct usb_interface *intf, const struct usb_device_id *id)
{
    if (!id || !intf || !intf->cur_altsetting) return 0;
    struct usb_device *udev = interface_to_usbdev(intf);
    if (!usb_match_device(udev, id)) return 0;
    const struct usb_interface_descriptor *desc = &intf->cur_altsetting->desc;
    u16 flags = id->match_flags;
    if (udev->descriptor.bDeviceClass == USB_CLASS_VENDOR_SPEC &&
        !(flags & USB_DEVICE_ID_MATCH_VENDOR) &&
        (flags & (USB_DEVICE_ID_MATCH_INT_INFO | USB_DEVICE_ID_MATCH_INT_NUMBER))) return 0;
    if ((flags & USB_DEVICE_ID_MATCH_INT_CLASS) && desc->bInterfaceClass != id->bInterfaceClass) return 0;
    if ((flags & USB_DEVICE_ID_MATCH_INT_SUBCLASS) && desc->bInterfaceSubClass != id->bInterfaceSubClass) return 0;
    if ((flags & USB_DEVICE_ID_MATCH_INT_PROTOCOL) && desc->bInterfaceProtocol != id->bInterfaceProtocol) return 0;
    if ((flags & USB_DEVICE_ID_MATCH_INT_NUMBER) && desc->bInterfaceNumber != id->bInterfaceNumber) return 0;
    return 1;
}
EXPORT_SYMBOL_GPL(usb_match_one_id);

/** @brief Return the first matching entry of a zero-terminated driver's ID table. */
const struct usb_device_id *usb_match_id(struct usb_interface *intf, const struct usb_device_id *ids)
{
    if (!ids) return NULL;
    while (ids->idVendor || ids->idProduct || ids->bDeviceClass || ids->bInterfaceClass || ids->driver_info) {
        if (usb_match_one_id(intf, ids)) return ids;
        ++ids;
    }
    return NULL;
}
EXPORT_SYMBOL_GPL(usb_match_id);

static int usb_device_match(struct device *dev, const struct device_driver *driver)
{
    if (!is_usb_interface(dev)) return 0;
    const struct usb_driver *drv = container_of(driver, const struct usb_driver, driver);
    return usb_match_id(to_usb_interface(dev), drv->id_table) != NULL;
}

static int usb_probe_interface(struct device *dev)
{
    struct usb_driver *drv = to_usb_driver(dev->driver);
    struct usb_interface *intf = to_usb_interface(dev);
    struct usb_device *udev = interface_to_usbdev(intf);
    if (!intf->authorized || !udev->authorized || intf->unregistering ||
        udev->state != USB_STATE_CONFIGURED) return -ENODEV;
    const struct usb_device_id *id = usb_match_id(intf, drv->id_table);
    if (!id) return -ENODEV;
    intf->condition = USB_INTERFACE_BINDING;
    int ret = drv->probe(intf, id);
    intf->condition = ret ? USB_INTERFACE_UNBOUND : USB_INTERFACE_BOUND;
    if (ret) {
        intf->needs_remote_wakeup = 0;
        usb_set_intfdata(intf, NULL);
    }
    return ret;
}

static int usb_unbind_interface(struct device *dev)
{
    struct usb_driver *drv = to_usb_driver(dev->driver);
    struct usb_interface *intf = to_usb_interface(dev);
    intf->condition = USB_INTERFACE_UNBINDING;
    drv->disconnect(intf);
    usb_set_intfdata(intf, NULL);
    intf->needs_remote_wakeup = 0;
    intf->condition = USB_INTERFACE_UNBOUND;
    return 0;
}

static void usb_shutdown_interface(struct device *dev)
{
    struct usb_driver *drv = to_usb_driver(dev->driver);
    if (drv->shutdown) drv->shutdown(to_usb_interface(dev));
}

const struct bus_type usb_bus_type = {
    .name = "usb",
    .match = usb_device_match,
};

/** @brief Claim an additional interface of the same USB device from probe.
 * @return Zero or a negative errno. The caller serializes configuration changes.
 */
int usb_driver_claim_interface(struct usb_driver *drv, struct usb_interface *intf, void *data)
{
    if (!intf || intf->unregistering) return -ENODEV;
    if (intf->dev.driver) return -EBUSY;
    if (!intf->authorized) return -ENODEV;
    intf->dev.driver = &drv->driver;
    intf->condition = USB_INTERFACE_BOUND;
    intf->needs_binding = 0;
    usb_set_intfdata(intf, data);
    if (!device_is_registered(&intf->dev)) return 0;
    int ret = device_bind_driver(&intf->dev);
    if (ret) {
        intf->dev.driver = NULL;
        intf->condition = USB_INTERFACE_UNBOUND;
        usb_set_intfdata(intf, NULL);
    }
    return ret;
}
EXPORT_SYMBOL_GPL(usb_driver_claim_interface);

/** @brief Release only an interface currently bound to the calling driver. */
void usb_driver_release_interface(struct usb_driver *drv, struct usb_interface *intf)
{
    if (!intf || intf->dev.driver != &drv->driver || intf->condition != USB_INTERFACE_BOUND) return;
    device_release_driver(&intf->dev);
}
EXPORT_SYMBOL_GPL(usb_driver_release_interface);

/** @brief Register an interface driver and match it against existing USB interfaces. */
int usb_register_driver(struct usb_driver *drv, struct module *owner, const char *name)
{
    if (!drv || !drv->name || !drv->probe || !drv->disconnect) return -EINVAL;
    drv->driver.name = drv->name;
    drv->driver.bus = &usb_bus_type;
    drv->driver.owner = owner;
    drv->driver.mod_name = name;
    drv->driver.probe = usb_probe_interface;
    drv->driver.remove = usb_unbind_interface;
    drv->driver.shutdown = usb_shutdown_interface;
    spin_lock_init(&drv->dynids.lock);
    INIT_LIST_HEAD(&drv->dynids.list);
    return driver_register(&drv->driver);
}
EXPORT_SYMBOL_GPL(usb_register_driver);

/** @brief Unbind all interfaces before the driver releases its code and tables. */
void usb_deregister(struct usb_driver *drv)
{
    driver_unregister(&drv->driver);
}
EXPORT_SYMBOL_GPL(usb_deregister);
