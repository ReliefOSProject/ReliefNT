/* SPDX-License-Identifier: Apache-2.0 */
#include "usb.h"
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/rwsem.h>
#include <linux/sprintf.h>
#include <linux/string.h>

#define MAX_USB_MINORS 256
static DECLARE_RWSEM(minor_rwsem);
static struct usb_interface *usb_minors[MAX_USB_MINORS];

/** @brief Look up a minor while its class driver's open method holds the read lock. */
struct usb_interface *usb_find_interface(struct usb_driver *drv, int minor)
{
    if (minor < 0 || minor >= MAX_USB_MINORS) return NULL;
    struct usb_interface *intf = usb_minors[minor];
    return intf && intf->dev.driver == &drv->driver ? intf : NULL;
}
EXPORT_SYMBOL_GPL(usb_find_interface);

static int usb_open(struct inode *inode, struct file *file)
{
    int ret = -ENODEV;
    unsigned int minor = iminor(inode);
    if (minor >= MAX_USB_MINORS) return ret;
    down_read(&minor_rwsem);
    struct usb_interface *intf = usb_minors[minor];
    if (intf && !intf->unregistering) {
        struct usb_class_driver *drv = dev_get_drvdata(intf->usb_dev);
        const struct file_operations *ops = fops_get(drv->fops);
        if (ops) {
            replace_fops(file, ops);
            if (ops->open) ret = ops->open(inode, file);
        }
    }
    up_read(&minor_rwsem);
    return ret;
}

static const struct file_operations usb_fops = {
    .owner = THIS_MODULE, .open = usb_open, .llseek = noop_llseek,
};

static char *usb_devnode(const struct device *dev, umode_t *mode)
{
    struct usb_class_driver *drv = dev_get_drvdata(dev);
    return drv->devnode ? drv->devnode(dev, mode) : NULL;
}
const struct class usbmisc_class = { .name = "usbmisc", .devnode = usb_devnode };

int usb_major_init(void) { return register_chrdev(USB_MAJOR, "usb", &usb_fops); }
void usb_major_cleanup(void) { unregister_chrdev(USB_MAJOR, "usb"); }

/** @brief Allocate a USB character minor and publish its class device atomically.
 * @return Zero or a negative errno. An unsuccessful registration reserves no minor.
 */
int usb_register_dev(struct usb_interface *intf, struct usb_class_driver *drv)
{
    if (!intf || !drv || !drv->fops || !drv->name || drv->minor_base < 0) return -EINVAL;
    down_write(&minor_rwsem);
    int ret = -EADDRINUSE;
    if (intf->minor >= 0) goto out;
    int n = drv->minor_base;
    while (n < MAX_USB_MINORS && usb_minors[n]) ++n;
    if (n >= MAX_USB_MINORS) { ret = -EXFULL; goto out; }
    char name[64];
    snprintf(name, sizeof(name), drv->name, n - drv->minor_base);
    char *slash = strrchr(name, '/');
    intf->minor = n;
    struct device *dev = device_create(&usbmisc_class, &intf->dev, MKDEV(USB_MAJOR, n),
                                       drv, "%s", slash ? slash + 1 : name);
    if (IS_ERR(dev)) {
        intf->minor = -1;
        ret = PTR_ERR(dev);
        goto out;
    }
    intf->usb_dev = dev;
    usb_minors[n] = intf;
    ret = 0;
out:
    up_write(&minor_rwsem);
    return ret;
}
EXPORT_SYMBOL_GPL(usb_register_dev);

/** @brief Stop new opens before giving the minor to a different interface. */
void usb_deregister_dev(struct usb_interface *intf, struct usb_class_driver *drv)
{
    (void)drv;
    down_write(&minor_rwsem);
    int n = intf->minor;
    if (n >= 0 && n < MAX_USB_MINORS && usb_minors[n] == intf) {
        usb_minors[n] = NULL;
        device_destroy(&usbmisc_class, MKDEV(USB_MAJOR, n));
        intf->minor = -1;
        intf->usb_dev = NULL;
    }
    up_write(&minor_rwsem);
}
EXPORT_SYMBOL_GPL(usb_deregister_dev);
