/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_USB_HCD_H
#define __LINUX_USB_HCD_H
#include <linux/usb.h>
#include <linux/ioport.h>
#include <linux/timer.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <uapi/linux/usb/ch11.h>

int usb_get_configuration(struct usb_device *dev);
void usb_destroy_configuration(struct usb_device *dev);
int usb_new_device(struct usb_device *dev);
void usb_disconnect(struct usb_device **pdev);
struct usb_tt {
    struct usb_device *hub;
    int multi;
    unsigned int think_time;
    void *hcpriv;
    spinlock_t lock;
    struct list_head clear_list;
    struct work_struct clear_work;
};
struct usb_tt_clear {
    struct list_head clear_list;
    unsigned int tt;
    u16 devinfo;
    struct usb_hcd *hcd;
    struct usb_host_endpoint *ep;
};
int usb_hub_clear_tt_buffer(struct urb *urb);
#define usb_gettoggle(dev, ep, out) (((dev)->toggle[!(out)] >> (ep)) & 1u)
#define usb_settoggle(dev, ep, out, value) do { \
    unsigned int *__bits = &(dev)->toggle[!(out)]; \
    *__bits = (*__bits & ~(1u << (ep))) | ((unsigned int)!!(value) << (ep)); \
} while (0)
#define HUB_CLASS_REQ(dir, type, request) (((type | dir) << 8) | (request))
#define ClearHubFeature  HUB_CLASS_REQ(USB_DIR_OUT, USB_RT_HUB, USB_REQ_CLEAR_FEATURE)
#define ClearPortFeature HUB_CLASS_REQ(USB_DIR_OUT, USB_RT_PORT, USB_REQ_CLEAR_FEATURE)
#define GetHubDescriptor HUB_CLASS_REQ(USB_DIR_IN, USB_RT_HUB, USB_REQ_GET_DESCRIPTOR)
#define GetHubStatus     HUB_CLASS_REQ(USB_DIR_IN, USB_RT_HUB, USB_REQ_GET_STATUS)
#define GetPortStatus    HUB_CLASS_REQ(USB_DIR_IN, USB_RT_PORT, USB_REQ_GET_STATUS)
#define SetHubFeature    HUB_CLASS_REQ(USB_DIR_OUT, USB_RT_HUB, USB_REQ_SET_FEATURE)
#define SetPortFeature   HUB_CLASS_REQ(USB_DIR_OUT, USB_RT_PORT, USB_REQ_SET_FEATURE)

struct usb_hcd {
    struct usb_bus self;
    struct kref kref;
    const char *product_desc;
    struct timer_list rh_timer;
    struct urb *status_urb;
    const struct hc_driver *driver;
    struct phy *phy_roothub;
    unsigned long flags;
    unsigned int rh_registered:1, uses_new_polling:1, has_tt:1;
    unsigned int speed, irq;
    void __iomem *regs;
    resource_size_t rsrc_start, rsrc_len;
    unsigned int power_budget;
    struct mutex *address0_mutex, *bandwidth_mutex;
    struct usb_hcd *shared_hcd, *primary_hcd;
    int state;
    unsigned long hcd_priv[] __attribute__((aligned(sizeof(s64))));
};

#define HCD_FLAG_HW_ACCESSIBLE 0
#define HCD_FLAG_POLL_RH 2
#define HCD_FLAG_POLL_PENDING 3
#define HCD_FLAG_WAKEUP_PENDING 4
#define HCD_FLAG_RH_RUNNING 5
#define HCD_FLAG_DEAD 6
#define HCD_FLAG_INTF_AUTHORIZED 7
#define HCD_FLAG_DEFER_RH_REGISTER 8
#define HCD_HW_ACCESSIBLE(hcd) test_bit(HCD_FLAG_HW_ACCESSIBLE, &(hcd)->flags)
#define HCD_POLL_RH(hcd) test_bit(HCD_FLAG_POLL_RH, &(hcd)->flags)
#define HCD_POLL_PENDING(hcd) test_bit(HCD_FLAG_POLL_PENDING, &(hcd)->flags)
#define HCD_RH_RUNNING(hcd) test_bit(HCD_FLAG_RH_RUNNING, &(hcd)->flags)
#define HCD_DEAD(hcd) test_bit(HCD_FLAG_DEAD, &(hcd)->flags)
#define HC_STATE_HALT 0
#define HC_STATE_RUNNING 0x01
#define HC_STATE_QUIESCING 0x85
#define HC_STATE_RESUMING 0x84
#define HC_STATE_SUSPENDED 0x04
#define HC_IS_RUNNING(state) ((state) & 0x01)
#define HC_IS_SUSPENDED(state) ((state) & 0x04)

static inline struct usb_bus *hcd_to_bus(struct usb_hcd *hcd) { return &hcd->self; }
static inline struct usb_hcd *bus_to_hcd(struct usb_bus *bus) { return container_of(bus, struct usb_hcd, self); }

#define HCD_MEMORY 0x0001
#define HCD_DMA 0x0002
#define HCD_SHARED 0x0004
#define HCD_USB11 0x0010
#define HCD_USB2 0x0020
#define HCD_USB3 0x0040
#define HCD_USB31 0x0050
#define HCD_USB32 0x0060
#define HCD_MASK 0x0070
#define HCD_BH 0x0100
struct hc_driver {
    const char *description, *product_desc;
    size_t hcd_priv_size;
    irqreturn_t (*irq)(struct usb_hcd *hcd);
    int flags;
    int (*reset)(struct usb_hcd *hcd);
    int (*start)(struct usb_hcd *hcd);
    void (*stop)(struct usb_hcd *hcd);
    void (*shutdown)(struct usb_hcd *hcd);
    int (*get_frame_number)(struct usb_hcd *hcd);
    int (*map_urb_for_dma)(struct usb_hcd *, struct urb *, gfp_t);
    void (*unmap_urb_for_dma)(struct usb_hcd *, struct urb *);
    int (*urb_enqueue)(struct usb_hcd *hcd, struct urb *urb, gfp_t flags);
    int (*urb_dequeue)(struct usb_hcd *hcd, struct urb *urb, int status);
    void (*endpoint_disable)(struct usb_hcd *hcd, struct usb_host_endpoint *ep);
    void (*endpoint_reset)(struct usb_hcd *hcd, struct usb_host_endpoint *ep);
    int (*hub_status_data)(struct usb_hcd *hcd, char *buf);
    int (*hub_control)(struct usb_hcd *hcd, u16 request, u16 value, u16 index, char *buf, u16 length);
    int (*bus_suspend)(struct usb_hcd *hcd);
    int (*bus_resume)(struct usb_hcd *hcd);
    void (*clear_tt_buffer_complete)(struct usb_hcd *, struct usb_host_endpoint *);
    int (*add_endpoint)(struct usb_hcd *, struct usb_device *, struct usb_host_endpoint *);
    int (*drop_endpoint)(struct usb_hcd *, struct usb_device *, struct usb_host_endpoint *);
    int (*check_bandwidth)(struct usb_hcd *, struct usb_device *);
    void (*reset_bandwidth)(struct usb_hcd *, struct usb_device *);
    int (*address_device)(struct usb_hcd *, struct usb_device *, unsigned int);
    int (*enable_device)(struct usb_hcd *, struct usb_device *);
    int (*update_hub_device)(struct usb_hcd *, struct usb_device *, struct usb_tt *, gfp_t);
    int (*reset_device)(struct usb_hcd *, struct usb_device *);
    int (*alloc_dev)(struct usb_hcd *hcd, struct usb_device *dev);
    void (*free_dev)(struct usb_hcd *hcd, struct usb_device *dev);
};

static inline bool hcd_uses_dma(struct usb_hcd *hcd) { return hcd->driver->flags & HCD_DMA; }
struct usb_hcd *usb_create_hcd(const struct hc_driver *driver, struct device *dev, const char *bus_name);
struct usb_hcd *usb_create_shared_hcd(const struct hc_driver *driver, struct device *dev,
                                     const char *bus_name, struct usb_hcd *primary);
struct usb_hcd *usb_get_hcd(struct usb_hcd *hcd);
void usb_put_hcd(struct usb_hcd *hcd);
int usb_hcd_is_primary_hcd(struct usb_hcd *hcd);
int usb_add_hcd(struct usb_hcd *hcd, unsigned int irq, unsigned long flags);
void usb_remove_hcd(struct usb_hcd *hcd);
void usb_hcd_poll_rh_status(struct usb_hcd *hcd);
int usb_hcd_map_urb_for_dma(struct usb_hcd *hcd, struct urb *urb, gfp_t flags);
void usb_hcd_unmap_urb_setup_for_dma(struct usb_hcd *hcd, struct urb *urb);
void usb_hcd_unmap_urb_for_dma(struct usb_hcd *hcd, struct urb *urb);
int usb_hcd_link_urb_to_ep(struct usb_hcd *hcd, struct urb *urb);
void usb_hcd_unlink_urb_from_ep(struct usb_hcd *hcd, struct urb *urb);
int usb_hcd_alloc_bandwidth(struct usb_device *udev, struct usb_host_config *new_config,
                            struct usb_host_interface *old_alt, struct usb_host_interface *new_alt);
void usb_hcd_disable_endpoint(struct usb_device *udev, struct usb_host_endpoint *ep);
void usb_hcd_reset_endpoint(struct usb_device *udev, struct usb_host_endpoint *ep);
void usb_hcd_flush_endpoint(struct usb_device *udev, struct usb_host_endpoint *ep);
int usb_hcd_check_unlink_urb(struct usb_hcd *hcd, struct urb *urb, int status);
void usb_hcd_giveback_urb(struct usb_hcd *hcd, struct urb *urb, int status);
void usb_hc_died(struct usb_hcd *hcd);
struct pci_dev;
int usb_hcd_pci_probe(struct pci_dev *pdev, const struct hc_driver *driver);
void usb_hcd_pci_remove(struct pci_dev *pdev);
void usb_hcd_pci_shutdown(struct pci_dev *pdev);
irqreturn_t usb_hcd_irq(int irq, void *data);
#endif
