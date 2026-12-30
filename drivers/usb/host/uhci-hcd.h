/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __UHCI_HCD_H
#define __UHCI_HCD_H
#include <linux/usb/hcd.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/printk.h>
#include <linux/string.h>

#define USBCMD 0x00
#define USBSTS 0x02
#define USBINTR 0x04
#define USBFRNUM 0x06
#define USBFLBASEADD 0x08
#define USBSOF 0x0c
#define USBPORTSC1 0x10
#define USBCMD_RS BIT(0)
#define USBCMD_HCRESET BIT(1)
#define USBCMD_CF BIT(6)
#define USBCMD_MAXP BIT(7)
#define USBSTS_HCH BIT(5)
#define USBPORTSC_CCS BIT(0)
#define USBPORTSC_CSC BIT(1)
#define USBPORTSC_PE BIT(2)
#define USBPORTSC_PEC BIT(3)
#define USBPORTSC_RD BIT(6)
#define USBPORTSC_LSDA BIT(8)
#define USBPORTSC_PR BIT(9)
#define USBPORTSC_OC BIT(10)
#define USBPORTSC_OCC BIT(11)
#define USBPORTSC_SUSP BIT(12)
#define USBPORTSC_RWC (USBPORTSC_CSC | USBPORTSC_PEC | USBPORTSC_OCC)

#define UHCI_PTR_TERM BIT(0)
#define UHCI_PTR_QH BIT(1)
#define UHCI_PTR_DEPTH BIT(2)
#define TD_CTRL_SPD BIT(29)
#define TD_CTRL_C_ERR_MASK (3u << 27)
#define TD_CTRL_LS BIT(26)
#define TD_CTRL_IOC BIT(24)
#define TD_CTRL_ACTIVE BIT(23)
#define TD_CTRL_STALLED BIT(22)
#define TD_CTRL_DBUFERR BIT(21)
#define TD_CTRL_BABBLE BIT(20)
#define TD_CTRL_CRCTIMEO BIT(18)
#define TD_CTRL_BITSTUFF BIT(17)
#define USB_PID_IN 0x69
#define USB_PID_OUT 0xe1
#define USB_PID_SETUP 0x2d
#define UHCI_NUMFRAMES 1024
#define UHCI_NUM_SKELQH 8
#define UHCI_RH_MAXCHILD 7

struct uhci_td {
    volatile __le32 link, status, token, buffer;
} __attribute__((aligned(16)));

struct uhci_qh_hw {
    volatile __le32 link, element;
} __attribute__((aligned(16)));

struct uhci_schedule {
    __le32 frame[UHCI_NUMFRAMES];
    struct uhci_qh_hw skelqh[UHCI_NUM_SKELQH];
};

struct uhci_dma {
    void *cpu;
    dma_addr_t handle;
    size_t size;
    struct list_head node;
    unsigned int frame;
};

struct urb_priv {
    struct uhci_dma dma;
    struct urb *urb;
    unsigned int ntd, cursor;
    int result;
    struct uhci_td td[];
};

struct uhci_qh {
    struct uhci_qh_hw hw;
    struct uhci_dma dma;
    struct list_head node;
    struct usb_host_endpoint *ep;
    struct urb_priv *active;
    unsigned int skel, unlink_frame;
    bool unlinking;
};

struct uhci_hcd {
    unsigned long io_addr;
    spinlock_t lock;
    struct uhci_schedule *schedule;
    dma_addr_t frame_dma_handle;
    struct list_head qh_list, retired;
    unsigned long port_c_reset, port_c_suspend;
    unsigned int rh_numports;
    bool running;
};

static inline struct uhci_hcd *hcd_to_uhci(struct usb_hcd *hcd)
{
    return (struct uhci_hcd *)hcd->hcd_priv;
}

static inline struct usb_hcd *uhci_to_hcd(struct uhci_hcd *uhci)
{
    return container_of((void *)uhci, struct usb_hcd, hcd_priv);
}

static inline u16 uhci_readw(struct uhci_hcd *uhci, unsigned int reg)
{
    return inw(uhci->io_addr + reg);
}

static inline void uhci_writew(struct uhci_hcd *uhci, u16 value, unsigned int reg)
{
    outw(value, uhci->io_addr + reg);
}

static inline int uhci_get_frame_number(struct usb_hcd *hcd)
{
    return uhci_readw(hcd_to_uhci(hcd), USBFRNUM) & (UHCI_NUMFRAMES - 1);
}

void uhci_init_schedule(struct uhci_hcd *uhci);
void uhci_scan_schedule(struct uhci_hcd *uhci);
void uhci_free_schedule(struct uhci_hcd *uhci);
int uhci_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags);
int uhci_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status);
void uhci_endpoint_disable(struct usb_hcd *hcd, struct usb_host_endpoint *ep);
int uhci_hub_status_data(struct usb_hcd *hcd, char *buf);
int uhci_hub_control(struct usb_hcd *hcd, u16 request, u16 value, u16 index, char *buf, u16 len);
#endif
