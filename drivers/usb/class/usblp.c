/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/usb.h>
#include <linux/errno.h>
#include <linux/lp.h>
#include <linux/poll.h>
#include <linux/sprintf.h>
#include <linux/uaccess.h>
#include <reliefnt/wait.h>

#define USBLP_BUF_SIZE 16384
#define USBLP_DEVICE_ID_SIZE 1024

struct usblp {
    struct kref kref;
    struct usb_device *dev, *root;
    struct mutex wmut;
    atomic_t used;
    unsigned int in, out;
    u8 ifnum, protocol, alt;
    bool present, abort;
};

static struct usb_driver usblp_driver;

static bool usblp_present(struct usblp *lp)
{
    return __atomic_load_n(&lp->present, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&lp->dev->state, __ATOMIC_ACQUIRE) != USB_STATE_NOTATTACHED;
}

static void usblp_delete(struct kref *ref)
{
    struct usblp *lp = container_of(ref, struct usblp, kref);
    mutex_destroy(&lp->wmut);
    usb_put_dev(lp->dev);
    kfree(lp);
}

static int usblp_open(struct inode *inode, struct file *file)
{
    struct usb_interface *intf = usb_find_interface(&usblp_driver, iminor(inode));
    struct usblp *lp = intf ? usb_get_intfdata(intf) : NULL;
    if (!lp || !usblp_present(lp)) return -ENODEV;
    if (atomic_cmpxchg(&lp->used, 0, 1)) return -EBUSY;
    kref_get(&lp->kref);
    file->private_data = lp;
    return stream_open(inode, file);
}

static int usblp_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct usblp *lp = file->private_data;
    file->private_data = NULL;
    atomic_set(&lp->used, 0);
    kref_put(&lp->kref, usblp_delete);
    return 0;
}

static int usblp_lock(struct usblp *lp, struct file *file)
{
    if (!usblp_present(lp)) return -ENODEV;
    if (file->f_flags & LINUX_O_NONBLOCK) {
        if (!usb_trylock_device(lp->root)) return -EAGAIN;
    } else if (usb_lock_device_interruptible(lp->root)) return -EINTR;
    if (usblp_present(lp)) return 0;
    usb_unlock_device(lp->root);
    return -ENODEV;
}

/* Never replay a partially accepted write on stall recovery. */
static int usblp_bulk(struct usblp *lp, unsigned int pipe, void *buf, int len, int *actual)
{
    int ret = usb_bulk_msg(lp->dev, pipe, buf, len, actual, 5000);
    if (ret == -EPIPE && !*actual && usblp_present(lp)) {
        ret = usb_clear_halt(lp->dev, pipe);
        if (!ret) ret = usb_bulk_msg(lp->dev, pipe, buf, len, actual, 5000);
    }
    return (unsigned int)*actual > (unsigned int)len ? -EPROTO : ret;
}

static ssize_t usblp_read(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
    (void)pos;
    struct usblp *lp = file->private_data;
    if (!lp->in) return -EINVAL;
    if (!len) return 0;
    if (len > USBLP_BUF_SIZE) len = USBLP_BUF_SIZE;
    u8 *data = kmalloc(len, GFP_KERNEL);
    if (!data) return -ENOMEM;
    int ret = usblp_lock(lp, file);
    if (!ret) {
        int actual = 0;
        ret = usblp_bulk(lp, lp->in, data, len, &actual);
        usb_unlock_device(lp->root);
        if (actual > 0 && (size_t)actual <= len)
            ret = copy_to_user(buf, data, actual) ? -EFAULT : actual;
    }
    kfree(data);
    return ret;
}

static ssize_t usblp_write(struct file *file, const char __user *buf, size_t len, loff_t *pos)
{
    (void)pos;
    struct usblp *lp = file->private_data;
    if (!len) return 0;
    if (file->f_flags & LINUX_O_NONBLOCK) {
        if (!mutex_trylock(&lp->wmut)) return -EAGAIN;
    } else if (mutex_lock_interruptible(&lp->wmut)) return -EINTR;
    u8 *data = kmalloc(len < USBLP_BUF_SIZE ? len : USBLP_BUF_SIZE, GFP_KERNEL);
    int ret = data ? 0 : -ENOMEM;
    size_t done = 0;
    while (!ret && done < len) {
        size_t chunk = len - done;
        if (chunk > USBLP_BUF_SIZE) chunk = USBLP_BUF_SIZE;
        if (copy_from_user(data, buf + done, chunk)) { ret = -EFAULT; break; }
        ret = usblp_lock(lp, file);
        if (ret) break;
        int actual = 0;
        ret = usblp_bulk(lp, lp->out, data, chunk, &actual);
        usb_unlock_device(lp->root);
        if ((unsigned int)actual > chunk) break;
        done += actual;
        if ((size_t)actual != chunk) {
            if (!actual && !ret) ret = -EIO;
            break;
        }
    }
    kfree(data);
    mutex_unlock(&lp->wmut);
    kernel_poll_readiness_notify();
    return done ? (ssize_t)done : ret;
}

static __poll_t usblp_poll(struct file *file, poll_table *wait)
{
    (void)wait;
    struct usblp *lp = file->private_data;
    if (!usblp_present(lp)) return POLLERR | POLLHUP;
    return mutex_is_locked(&lp->wmut) ? 0 : POLLOUT | POLLWRNORM;
}

static int usblp_get_id(struct usblp *lp, void __user *arg, unsigned int len)
{
    u8 *id = kzalloc(USBLP_DEVICE_ID_SIZE, GFP_KERNEL);
    if (!id) return -ENOMEM;
    int ret = usb_control_msg(lp->dev, usb_rcvctrlpipe(lp->dev, 0), 0,
                              USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0,
                              ((u16)lp->ifnum << 8) | lp->alt, id,
                              USBLP_DEVICE_ID_SIZE - 1, USB_CTRL_GET_TIMEOUT);
    if (ret >= 2) {
        unsigned int size = (unsigned int)id[0] * 256 + id[1];
        if (size > (unsigned int)ret) size = ret;
        if (size > len) size = len;
        ret = copy_to_user(arg, id, size) ? -EFAULT : 0;
    } else if (ret >= 0) ret = -EIO;
    kfree(id);
    return ret;
}

static long usblp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    struct usblp *lp = file->private_data;
    struct usb_device *dev = lp->dev;
    void __user *ptr = (void __user *)arg;
    int ret = usblp_lock(lp, file);
    if (ret) return ret;
    if (cmd == LPGETSTATUS) {
        u8 status = 0;
        ret = usb_control_msg(dev, usb_rcvctrlpipe(dev, 0), 1,
                              USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
                              0, lp->ifnum, &status, 1, USB_CTRL_GET_TIMEOUT);
        ret = ret == 1 ? put_user((int)status, (int __user *)ptr) : -EIO;
    } else if (cmd == LPABORT) {
        lp->abort = !!arg;
    } else if (_IOC_TYPE(cmd) != 'P') ret = -ENOTTY;
    else if (_IOC_NR(cmd) == 1) {
        ret = _IOC_DIR(cmd) == _IOC_READ ? usblp_get_id(lp, ptr, _IOC_SIZE(cmd)) : -EINVAL;
    } else if (_IOC_NR(cmd) == 2 || _IOC_NR(cmd) == 5 || _IOC_NR(cmd) == 6) {
        int pair[2];
        if (_IOC_NR(cmd) == 2) {
            pair[0] = lp->protocol;
            pair[1] = 1 << lp->protocol;
        } else if (_IOC_NR(cmd) == 5) {
            pair[0] = dev->bus->busnum;
            pair[1] = dev->devnum;
        } else {
            pair[0] = le16_to_cpu(dev->descriptor.idVendor);
            pair[1] = le16_to_cpu(dev->descriptor.idProduct);
        }
        if (_IOC_DIR(cmd) != _IOC_READ || _IOC_SIZE(cmd) < sizeof(pair)) ret = -EINVAL;
        else if (copy_to_user(ptr, pair, sizeof(pair))) ret = -EFAULT;
    } else if (_IOC_NR(cmd) == 7) {
        ret = _IOC_DIR(cmd) != _IOC_NONE ? -EINVAL :
              usb_control_msg(dev, usb_sndctrlpipe(dev, 0), 2, USB_TYPE_CLASS | USB_RECIP_OTHER,
                              0, lp->ifnum, NULL, 0, USB_CTRL_SET_TIMEOUT);
    } else ret = -ENOTTY;
    usb_unlock_device(lp->root);
    return ret;
}

static const struct file_operations usblp_fops = {
    .owner = THIS_MODULE,
    .open = usblp_open, .release = usblp_release,
    .read = usblp_read, .write = usblp_write,
    .unlocked_ioctl = usblp_ioctl, .poll = usblp_poll,
};

static char *usblp_devnode(const struct device *dev, umode_t *mode)
{
    (void)mode;
    return kasprintf(GFP_KERNEL, "usb/%s", dev_name(dev));
}
static struct usb_class_driver usblp_class = {
    .name = "lp%d", .devnode = usblp_devnode, .fops = &usblp_fops, .minor_base = 0,
};

static int usblp_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
    (void)id;
    struct usb_device *dev = interface_to_usbdev(intf);
    struct usb_host_interface *alt = intf->cur_altsetting;
    struct usb_endpoint_descriptor *in = NULL, *out;
    u8 protocol = alt->desc.bInterfaceProtocol;
    if (protocol < 1 || protocol > 3 ||
        usb_find_common_endpoints(alt, protocol > 1 ? &in : NULL, &out, NULL, NULL))
        return -ENODEV;
    struct usblp *lp = kzalloc(sizeof(*lp), GFP_KERNEL);
    if (!lp) return -ENOMEM;
    kref_init(&lp->kref);
    mutex_init(&lp->wmut);
    lp->dev = usb_get_dev(dev);
    lp->root = dev;
    while (lp->root->parent) lp->root = lp->root->parent;
    lp->ifnum = alt->desc.bInterfaceNumber;
    lp->alt = alt->desc.bAlternateSetting;
    lp->protocol = protocol;
    lp->out = usb_sndbulkpipe(dev, usb_endpoint_num(out));
    if (in) lp->in = usb_rcvbulkpipe(dev, usb_endpoint_num(in));
    lp->present = true;
    usb_set_intfdata(intf, lp);
    int ret = usb_register_dev(intf, &usblp_class);
    if (ret) {
        usb_set_intfdata(intf, NULL);
        kref_put(&lp->kref, usblp_delete);
    }
    return ret;
}

static void usblp_disconnect(struct usb_interface *intf)
{
    struct usblp *lp = usb_get_intfdata(intf);
    __atomic_store_n(&lp->present, false, __ATOMIC_RELEASE);
    usb_deregister_dev(intf, &usblp_class);
    usb_set_intfdata(intf, NULL);
    kernel_poll_readiness_notify();
    kref_put(&lp->kref, usblp_delete);
}

static const struct usb_device_id usblp_ids[] = {
    { USB_DEVICE_INFO(USB_CLASS_PRINTER, 1, 1) },
    { USB_DEVICE_INFO(USB_CLASS_PRINTER, 1, 2) },
    { USB_DEVICE_INFO(USB_CLASS_PRINTER, 1, 3) },
    { USB_INTERFACE_INFO(USB_CLASS_PRINTER, 1, 1) },
    { USB_INTERFACE_INFO(USB_CLASS_PRINTER, 1, 2) },
    { USB_INTERFACE_INFO(USB_CLASS_PRINTER, 1, 3) },
    { }
};
MODULE_DEVICE_TABLE(usb, usblp_ids);

static struct usb_driver usblp_driver = {
    .name = "usblp", .id_table = usblp_ids,
    .probe = usblp_probe, .disconnect = usblp_disconnect,
};
module_usb_driver(usblp_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("USB printer class");
