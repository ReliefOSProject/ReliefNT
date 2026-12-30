/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_USB_H
#define __LINUX_USB_H
#include <linux/usb/ch9.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/atomic.h>
#include <linux/dma-mapping.h>
#include <linux/pm.h>
#include <linux/fs.h>
#include <linux/sprintf.h>
#include <linux/uuid.h>
#ifndef __KERNEL__
typedef unsigned long kernel_ulong_t;
#endif
#include <linux/mod_devicetable.h>

#define USB_MAJOR 180
#define USB_DEVICE_MAJOR 189
struct usb_device;
struct usb_interface;
struct usb_tt;
struct urb;

struct usb_host_endpoint {
    struct usb_endpoint_descriptor desc;
    struct usb_ss_ep_comp_descriptor ss_ep_comp;
    struct usb_ssp_isoc_ep_comp_descriptor ssp_isoc_ep_comp;
    struct list_head urb_list;
    void *hcpriv;
    unsigned char *extra;
    int extralen;
    int enabled;
    int streams;
};

struct usb_bus {
    struct device *controller, *sysdev;
    int busnum;
    const char *bus_name;
    u8 uses_pio_for_control, otg_port;
    unsigned int sg_tablesize;
    int devnum_next;
    struct mutex devnum_next_mutex;
    unsigned long devmap[BITS_TO_LONGS(128)];
    struct usb_device *root_hub;
    unsigned int bandwidth_allocated, bandwidth_int_reqs, bandwidth_isoc_reqs;
    unsigned int bus_mA;
};

struct usb_device {
    int devnum;
    char devpath[16];
    u32 route;
    enum usb_device_state state;
    enum usb_device_speed speed;
    unsigned int rx_lanes, tx_lanes;
    struct usb_tt *tt;
    int ttport;
    unsigned int toggle[2];
    struct usb_device *parent;
    struct usb_bus *bus;
    struct usb_host_endpoint ep0;
    struct device dev;
    struct usb_device_descriptor descriptor;
    struct usb_host_config *config, *actconfig;
    char **rawdescriptors;
    struct usb_host_endpoint *ep_in[16], *ep_out[16];
    char *product, *manufacturer, *serial;
    unsigned short bus_mA;
    int maxchild;
    u8 devaddr;
    unsigned int portnum, level, slot_id;
    unsigned int authorized:1, can_submit:1;
    unsigned int quirks;
};

#define USB_MAXINTERFACES 32
#define USB_MAXCONFIG 8
struct usb_host_interface {
    struct usb_interface_descriptor desc;
    int extralen;
    unsigned char *extra;
    struct usb_host_endpoint *endpoint;
    char *string;
};
enum usb_interface_condition {
    USB_INTERFACE_UNBOUND, USB_INTERFACE_BINDING, USB_INTERFACE_BOUND, USB_INTERFACE_UNBINDING,
};
struct usb_interface {
    struct usb_host_interface *altsetting;
    struct usb_host_interface *cur_altsetting;
    unsigned int num_altsetting;
    struct usb_interface_assoc_descriptor *intf_assoc;
    int minor;
    enum usb_interface_condition condition;
    unsigned int sysfs_files_created:1, ep_devs_created:1, unregistering:1;
    unsigned int needs_remote_wakeup:1, needs_altsetting0:1, needs_binding:1;
    unsigned int resetting_device:1, authorized:1;
    struct device dev;
    struct device *usb_dev;
};
struct usb_interface_cache {
    unsigned int num_altsetting;
    struct kref ref;
    struct usb_host_interface altsetting[];
};
#define USB_MAXIADS (USB_MAXINTERFACES / 2)
struct usb_host_config {
    struct usb_config_descriptor desc;
    char *string;
    struct usb_interface_assoc_descriptor *intf_assoc[USB_MAXIADS];
    struct usb_interface *interface[USB_MAXINTERFACES];
    struct usb_interface_cache *intf_cache[USB_MAXINTERFACES];
    unsigned char *extra;
    int extralen;
};
#define to_usb_interface(d) container_of(d, struct usb_interface, dev)
#define interface_to_usbdev(intf) to_usb_device((intf)->dev.parent)
static inline void *usb_get_intfdata(struct usb_interface *intf)
{
    return dev_get_drvdata(&intf->dev);
}
static inline void usb_set_intfdata(struct usb_interface *intf, void *data)
{
    dev_set_drvdata(&intf->dev, data);
}
extern const struct device_type usb_if_device_type;
#define is_usb_interface(dev) ((dev)->type == &usb_if_device_type)
#define is_usb_device(dev) ((dev)->type == &usb_device_type)

#define USB_DEVICE_ID_MATCH_DEVICE (USB_DEVICE_ID_MATCH_VENDOR | USB_DEVICE_ID_MATCH_PRODUCT)
#define USB_DEVICE_ID_MATCH_DEV_RANGE (USB_DEVICE_ID_MATCH_DEV_LO | USB_DEVICE_ID_MATCH_DEV_HI)
#define USB_DEVICE_ID_MATCH_DEVICE_AND_VERSION (USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_DEV_RANGE)
#define USB_DEVICE_ID_MATCH_DEV_INFO (USB_DEVICE_ID_MATCH_DEV_CLASS | USB_DEVICE_ID_MATCH_DEV_SUBCLASS | USB_DEVICE_ID_MATCH_DEV_PROTOCOL)
#define USB_DEVICE_ID_MATCH_INT_INFO (USB_DEVICE_ID_MATCH_INT_CLASS | USB_DEVICE_ID_MATCH_INT_SUBCLASS | USB_DEVICE_ID_MATCH_INT_PROTOCOL)
#define USB_DEVICE(v, p) \
    .idVendor = (v), .idProduct = (p), .match_flags = USB_DEVICE_ID_MATCH_DEVICE
#define USB_DEVICE_VER(v, p, lo, hi) \
    .idVendor = (v), .idProduct = (p), .bcdDevice_lo = (lo), .bcdDevice_hi = (hi), \
    .match_flags = USB_DEVICE_ID_MATCH_DEVICE_AND_VERSION
#define USB_DEVICE_INTERFACE_CLASS(v, p, cl) \
    .idVendor = (v), .idProduct = (p), .bInterfaceClass = (cl), \
    .match_flags = USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_INT_CLASS
#define USB_DEVICE_INTERFACE_PROTOCOL(v, p, pr) \
    .idVendor = (v), .idProduct = (p), .bInterfaceProtocol = (pr), \
    .match_flags = USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_INT_PROTOCOL
#define USB_DEVICE_INTERFACE_NUMBER(v, p, num) \
    .idVendor = (v), .idProduct = (p), .bInterfaceNumber = (num), \
    .match_flags = USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_INT_NUMBER
#define USB_DEVICE_INFO(cl, sc, pr) \
    .bDeviceClass = (cl), .bDeviceSubClass = (sc), .bDeviceProtocol = (pr), \
    .match_flags = USB_DEVICE_ID_MATCH_DEV_INFO
#define USB_INTERFACE_INFO(cl, sc, pr) \
    .bInterfaceClass = (cl), .bInterfaceSubClass = (sc), .bInterfaceProtocol = (pr), \
    .match_flags = USB_DEVICE_ID_MATCH_INT_INFO
#define USB_DEVICE_AND_INTERFACE_INFO(v, p, cl, sc, pr) \
    .idVendor = (v), .idProduct = (p), .bInterfaceClass = (cl), \
    .bInterfaceSubClass = (sc), .bInterfaceProtocol = (pr), \
    .match_flags = USB_DEVICE_ID_MATCH_DEVICE | USB_DEVICE_ID_MATCH_INT_INFO
#define USB_VENDOR_AND_INTERFACE_INFO(v, cl, sc, pr) \
    .idVendor = (v), .bInterfaceClass = (cl), .bInterfaceSubClass = (sc), \
    .bInterfaceProtocol = (pr), .match_flags = USB_DEVICE_ID_MATCH_VENDOR | USB_DEVICE_ID_MATCH_INT_INFO

struct usb_dynids {
    spinlock_t lock;
    struct list_head list;
};
struct usb_driver {
    const char *name;
    int (*probe)(struct usb_interface *, const struct usb_device_id *);
    void (*disconnect)(struct usb_interface *);
    int (*unlocked_ioctl)(struct usb_interface *, unsigned int, void *);
    int (*suspend)(struct usb_interface *, pm_message_t);
    int (*resume)(struct usb_interface *);
    int (*reset_resume)(struct usb_interface *);
    int (*pre_reset)(struct usb_interface *);
    int (*post_reset)(struct usb_interface *);
    void (*shutdown)(struct usb_interface *);
    const struct usb_device_id *id_table;
    const struct attribute_group **dev_groups;
    struct usb_dynids dynids;
    struct device_driver driver;
    unsigned int no_dynamic_id:1, supports_autosuspend:1, disable_hub_initiated_lpm:1, soft_unbind:1;
};
#define to_usb_driver(d) container_of(d, struct usb_driver, driver)
int usb_match_one_id(struct usb_interface *intf, const struct usb_device_id *id);
const struct usb_device_id *usb_match_id(struct usb_interface *intf, const struct usb_device_id *ids);
int usb_register_driver(struct usb_driver *driver, struct module *owner, const char *name);
void usb_deregister(struct usb_driver *driver);
int usb_driver_claim_interface(struct usb_driver *driver, struct usb_interface *intf, void *data);
void usb_driver_release_interface(struct usb_driver *driver, struct usb_interface *intf);
static inline int usb_interface_claimed(struct usb_interface *intf) { return !!intf->dev.driver; }
#define usb_register(drv) usb_register_driver(drv, THIS_MODULE, KBUILD_MODNAME)
#define module_usb_driver(drv) module_driver(drv, usb_register, usb_deregister)

struct usb_class_driver {
    char *name;
    char *(*devnode)(const struct device *, umode_t *);
    const struct file_operations *fops;
    int minor_base;
};
int usb_register_dev(struct usb_interface *intf, struct usb_class_driver *class_driver);
void usb_deregister_dev(struct usb_interface *intf, struct usb_class_driver *class_driver);
struct usb_interface *usb_find_interface(struct usb_driver *drv, int minor);
struct usb_interface *usb_get_intf(struct usb_interface *intf);
void usb_put_intf(struct usb_interface *intf);
int usb_find_common_endpoints(struct usb_host_interface *alt, struct usb_endpoint_descriptor **bulk_in,
                              struct usb_endpoint_descriptor **bulk_out, struct usb_endpoint_descriptor **int_in,
                              struct usb_endpoint_descriptor **int_out);
int usb_find_common_endpoints_reverse(struct usb_host_interface *alt, struct usb_endpoint_descriptor **bulk_in,
                                      struct usb_endpoint_descriptor **bulk_out, struct usb_endpoint_descriptor **int_in,
                                      struct usb_endpoint_descriptor **int_out);
static inline int usb_find_bulk_in_endpoint(struct usb_host_interface *alt, struct usb_endpoint_descriptor **ep)
{
    return usb_find_common_endpoints(alt, ep, NULL, NULL, NULL);
}
static inline int usb_find_bulk_out_endpoint(struct usb_host_interface *alt, struct usb_endpoint_descriptor **ep)
{
    return usb_find_common_endpoints(alt, NULL, ep, NULL, NULL);
}
static inline int usb_find_int_in_endpoint(struct usb_host_interface *alt, struct usb_endpoint_descriptor **ep)
{
    return usb_find_common_endpoints(alt, NULL, NULL, ep, NULL);
}
static inline int usb_find_int_out_endpoint(struct usb_host_interface *alt, struct usb_endpoint_descriptor **ep)
{
    return usb_find_common_endpoints(alt, NULL, NULL, NULL, ep);
}
struct usb_host_interface *usb_find_alt_setting(struct usb_host_config *config,
                                                  unsigned int iface_num, unsigned int alt_num);
int usb_set_interface(struct usb_device *dev, int ifnum, int alternate);
int usb_choose_configuration(struct usb_device *dev);
int usb_set_configuration(struct usb_device *dev, int configuration);
int usb_reset_configuration(struct usb_device *dev);
struct usb_interface *usb_ifnum_to_if(const struct usb_device *dev, unsigned int ifnum);
struct usb_host_interface *usb_altnum_to_altsetting(const struct usb_interface *intf,
                                                   unsigned int altnum);
#define usb_lock_device(udev) device_lock(&(udev)->dev)
#define usb_unlock_device(udev) device_unlock(&(udev)->dev)
#define usb_trylock_device(udev) device_trylock(&(udev)->dev)
#define usb_lock_device_interruptible(udev) device_lock_interruptible(&(udev)->dev)
#define to_usb_device(d) container_of(d, struct usb_device, dev)
extern const struct bus_type usb_bus_type;
extern const struct device_type usb_device_type;
struct usb_device *usb_hub_find_child(struct usb_device *hdev, int port1);
#define usb_hub_for_each_child(hdev, port, child) \
    for ((port) = 1; (port) <= (hdev)->maxchild; ++(port)) \
        if (((child) = usb_hub_find_child((hdev), (port))) != NULL)
struct usb_device *usb_alloc_dev(struct usb_device *parent, struct usb_bus *bus, unsigned int port);
struct usb_device *usb_get_dev(struct usb_device *dev);
void usb_put_dev(struct usb_device *dev);
void usb_set_device_state(struct usb_device *dev, enum usb_device_state state);
static inline const char *usb_dev_name(struct usb_device *dev) { return dev_name(&dev->dev); }
static inline int usb_make_path(struct usb_device *dev, char *buf, size_t size)
{
    int n = snprintf(buf, size, "usb-%s-%s", dev->bus->bus_name, dev->devpath);
    return n < 0 || (size_t)n >= size ? -1 : n;
}

#define PIPE_ISOCHRONOUS 0
#define PIPE_INTERRUPT 1
#define PIPE_CONTROL 2
#define PIPE_BULK 3
#define usb_pipein(pipe) ((pipe) & USB_DIR_IN)
#define usb_pipeout(pipe) (!usb_pipein(pipe))
#define usb_pipedevice(pipe) (((pipe) >> 8) & 0x7f)
#define usb_pipeendpoint(pipe) (((pipe) >> 15) & 0xf)
#define usb_pipetype(pipe) (((pipe) >> 30) & 3)
#define usb_pipeisoc(pipe) (usb_pipetype(pipe) == PIPE_ISOCHRONOUS)
#define usb_pipeint(pipe) (usb_pipetype(pipe) == PIPE_INTERRUPT)
#define usb_pipecontrol(pipe) (usb_pipetype(pipe) == PIPE_CONTROL)
#define usb_pipebulk(pipe) (usb_pipetype(pipe) == PIPE_BULK)
static inline unsigned int __create_pipe(struct usb_device *dev, unsigned int ep)
{
    return ((unsigned int)dev->devnum << 8) | (ep << 15);
}
#define usb_sndctrlpipe(dev, ep) (((unsigned int)PIPE_CONTROL << 30U) | __create_pipe(dev, ep))
#define usb_rcvctrlpipe(dev, ep) (usb_sndctrlpipe(dev, ep) | USB_DIR_IN)
#define usb_sndbulkpipe(dev, ep) (((unsigned int)PIPE_BULK << 30U) | __create_pipe(dev, ep))
#define usb_rcvbulkpipe(dev, ep) (usb_sndbulkpipe(dev, ep) | USB_DIR_IN)
#define usb_sndintpipe(dev, ep) ((PIPE_INTERRUPT << 30U) | __create_pipe(dev, ep))
#define usb_rcvintpipe(dev, ep) (usb_sndintpipe(dev, ep) | USB_DIR_IN)
#define usb_sndisocpipe(dev, ep) ((PIPE_ISOCHRONOUS << 30U) | __create_pipe(dev, ep))
#define usb_rcvisocpipe(dev, ep) (usb_sndisocpipe(dev, ep) | USB_DIR_IN)
static inline struct usb_host_endpoint *usb_pipe_endpoint(struct usb_device *dev, unsigned int pipe)
{
    unsigned int ep = usb_pipeendpoint(pipe);
    return usb_pipein(pipe) ? dev->ep_in[ep] : dev->ep_out[ep];
}
static inline u16 usb_maxpacket(struct usb_device *dev, unsigned int pipe)
{
    struct usb_host_endpoint *ep = usb_pipe_endpoint(dev, pipe);
    return ep ? usb_endpoint_maxp(&ep->desc) : 0;
}

#define URB_SHORT_NOT_OK 0x0001
#define URB_ISO_ASAP 0x0002
#define URB_NO_TRANSFER_DMA_MAP 0x0004
#define URB_ZERO_PACKET 0x0040
#define URB_NO_INTERRUPT 0x0080
#define URB_FREE_BUFFER 0x0100
#define URB_DIR_IN 0x0200
#define URB_DIR_OUT 0
#define URB_DIR_MASK URB_DIR_IN
#define URB_DMA_MAP_SINGLE 0x00010000
#define URB_DMA_MAP_PAGE 0x00020000
#define URB_DMA_MAP_SG 0x00040000
#define URB_MAP_LOCAL 0x00080000
#define URB_SETUP_MAP_SINGLE 0x00100000
#define URB_SETUP_MAP_LOCAL 0x00200000
#define URB_DMA_SG_COMBINED 0x00400000
#define USB_CTRL_GET_TIMEOUT 5000
#define USB_CTRL_SET_TIMEOUT 5000

struct usb_iso_packet_descriptor {
    unsigned int offset, length, actual_length;
    int status;
};
struct usb_anchor {
    struct list_head urb_list;
    wait_queue_head_t wait;
    spinlock_t lock;
    atomic_t suspend_wakeups;
    unsigned int poisoned:1;
};
static inline void init_usb_anchor(struct usb_anchor *anchor)
{
    INIT_LIST_HEAD(&anchor->urb_list);
    init_waitqueue_head(&anchor->wait);
    spin_lock_init(&anchor->lock);
    atomic_set(&anchor->suspend_wakeups, 0);
    anchor->poisoned = 0;
}
typedef void (*usb_complete_t)(struct urb *urb);
struct urb {
    struct kref kref;
    int unlinked;
    void *hcpriv;
    atomic_t use_count, reject;
    struct list_head urb_list, anchor_list;
    struct usb_anchor *anchor;
    struct usb_device *dev;
    struct usb_host_endpoint *ep;
    unsigned int pipe, stream_id;
    int status;
    unsigned int transfer_flags;
    void *transfer_buffer;
    dma_addr_t transfer_dma;
    struct scatterlist *sg;
    int num_mapped_sgs, num_sgs;
    u32 transfer_buffer_length, actual_length;
    unsigned char *setup_packet;
    dma_addr_t setup_dma;
    int start_frame, number_of_packets, interval, error_count;
    void *context;
    usb_complete_t complete;
    struct usb_iso_packet_descriptor iso_frame_desc[];
};
static inline int usb_urb_dir_in(struct urb *urb) { return !!(urb->transfer_flags & URB_DIR_IN); }
static inline int usb_urb_dir_out(struct urb *urb) { return !usb_urb_dir_in(urb); }
static inline void usb_fill_bulk_urb(struct urb *urb, struct usb_device *dev,
                                     unsigned int pipe, void *data, int length,
                                     usb_complete_t complete, void *context)
{
    urb->dev = dev;
    urb->pipe = pipe;
    urb->transfer_buffer = data;
    urb->transfer_buffer_length = length;
    urb->complete = complete;
    urb->context = context;
}
static inline void usb_fill_control_urb(struct urb *urb, struct usb_device *dev,
                                        unsigned int pipe, unsigned char *setup,
                                        void *data, int length, usb_complete_t complete,
                                        void *context)
{
    usb_fill_bulk_urb(urb, dev, pipe, data, length, complete, context);
    urb->setup_packet = setup;
}
static inline void usb_fill_int_urb(struct urb *urb, struct usb_device *dev, unsigned int pipe,
                                    void *data, int length, usb_complete_t complete,
                                    void *context, int interval)
{
    usb_fill_bulk_urb(urb, dev, pipe, data, length, complete, context);
    if (dev->speed >= USB_SPEED_HIGH) {
        if (interval < 1) interval = 1;
        if (interval > 16) interval = 16;
        interval = 1 << (interval - 1);
    }
    urb->interval = interval;
    urb->start_frame = -1;
}
/** Allocate a coherent transfer buffer for a URB with URB_NO_TRANSFER_DMA_MAP. */
void *usb_alloc_coherent(struct usb_device *dev, size_t size, gfp_t flags, dma_addr_t *dma);
void usb_free_coherent(struct usb_device *dev, size_t size, void *addr, dma_addr_t dma);
void usb_init_urb(struct urb *urb);
struct urb *usb_alloc_urb(int iso_packets, gfp_t flags);
struct urb *usb_get_urb(struct urb *urb);
void usb_free_urb(struct urb *urb);
#define usb_put_urb usb_free_urb
int usb_submit_urb(struct urb *urb, gfp_t flags);
int usb_unlink_urb(struct urb *urb);
void usb_kill_urb(struct urb *urb);
void usb_poison_urb(struct urb *urb);
void usb_unpoison_urb(struct urb *urb);
void usb_block_urb(struct urb *urb);
void usb_anchor_urb(struct urb *urb, struct usb_anchor *anchor);
void usb_unanchor_urb(struct urb *urb);
void usb_anchor_suspend_wakeups(struct usb_anchor *anchor);
void usb_anchor_resume_wakeups(struct usb_anchor *anchor);
int usb_wait_anchor_empty_timeout(struct usb_anchor *anchor, unsigned int timeout);
void usb_kill_anchored_urbs(struct usb_anchor *anchor);
void usb_poison_anchored_urbs(struct usb_anchor *anchor);
void usb_unpoison_anchored_urbs(struct usb_anchor *anchor);
void usb_unlink_anchored_urbs(struct usb_anchor *anchor);
struct urb *usb_get_from_anchor(struct usb_anchor *anchor);
void usb_scuttle_anchored_urbs(struct usb_anchor *anchor);
int usb_anchor_empty(struct usb_anchor *anchor);
int usb_pipe_type_check(struct usb_device *dev, unsigned int pipe);
int usb_urb_ep_type_check(const struct urb *urb);
int usb_control_msg(struct usb_device *dev, unsigned int pipe, u8 request, u8 type,
                    u16 value, u16 index, void *data, u16 size, int timeout);
int usb_bulk_msg(struct usb_device *dev, unsigned int pipe, void *data, int len,
                 int *actual_length, int timeout);
int usb_interrupt_msg(struct usb_device *dev, unsigned int pipe, void *data, int len,
                      int *actual_length, int timeout);
int usb_clear_halt(struct usb_device *dev, int pipe);
void usb_reset_endpoint(struct usb_device *dev, unsigned int epaddr);
int __usb_get_extra_descriptor(char *buf, unsigned int size, unsigned char type, void **ptr, size_t min);
#define usb_get_extra_descriptor(ifp, type, ptr) \
    __usb_get_extra_descriptor((char *)(ifp)->extra, (ifp)->extralen, type, (void **)(ptr), sizeof(**(ptr)))
int usb_get_descriptor(struct usb_device *dev, u8 type, u8 index, void *buf, int size);
int usb_get_current_frame_number(struct usb_device *dev);
#endif
