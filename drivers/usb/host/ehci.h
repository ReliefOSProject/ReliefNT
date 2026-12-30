/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __EHCI_HCD_H
#define __EHCI_HCD_H
#include <linux/usb/hcd.h>
#include <linux/iopoll.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/errno.h>

#define EHCI_FRAME_COUNT 1024u
#define EHCI_MAX_PORTS 15u
#define EHCI_TERMINATE 1u
#define EHCI_LINK_QH 2u
#define EHCI_CMD 0x00u
#define EHCI_STATUS 0x04u
#define EHCI_INTR 0x08u
#define EHCI_FRINDEX 0x0cu
#define EHCI_SEGMENT 0x10u
#define EHCI_PERIODIC 0x14u
#define EHCI_ASYNC 0x18u
#define EHCI_CONFIGFLAG 0x40u
#define EHCI_PORTSC 0x44u
#define EHCI_RUN 1u
#define EHCI_RESET 2u
#define EHCI_PSE (1u << 4)
#define EHCI_ASE (1u << 5)
#define EHCI_HALTED (1u << 12)
#define EHCI_PSS (1u << 14)
#define EHCI_ASS (1u << 15)
#define EHCI_PORT_CONNECT 1u
#define EHCI_PORT_CHANGE 2u
#define EHCI_PORT_ENABLE 4u
#define EHCI_PORT_W1C 0x2au
#define EHCI_PORT_RESET (1u << 8)
#define EHCI_PORT_POWER (1u << 12)
#define EHCI_PORT_OWNER (1u << 13)
#define EHCI_TD_ACTIVE (1u << 7)
#define EHCI_TD_HALTED (1u << 6)
#define EHCI_TD_ERRORS (0x3cu)
#define EHCI_TD_XACTERR (1u << 3)
#define EHCI_TD_CERR_MASK (3u << 10)
#define EHCI_PID_OUT 0u
#define EHCI_PID_IN 1u
#define EHCI_PID_SETUP 2u

/* Extended buffer words are zero: all schedules/data use a 32-bit DMA mask.
 * Padding keeps every hardware object within one 4KiB page. */
struct ehci_qtd {
    volatile uint32_t next, alternate, token, buffer[5], high_buffer[5];
    uint32_t reserved[3];
} __attribute__((aligned(32)));
struct ehci_qh_hw {
    volatile uint32_t link, characteristics, capabilities, current;
    volatile uint32_t next, alternate, token, buffer[5], high_buffer[5];
    uint32_t reserved[15];
} __attribute__((aligned(32)));
struct ehci_dma {
    uint32_t frames[EHCI_FRAME_COUNT] __attribute__((aligned(4096)));
    struct ehci_qh_hw head;
};
struct ehci_bandwidth {
    uint16_t period, phase;
    uint8_t smask, cmask;
    uint32_t start_ns, complete_ns, tt_ns;
};
struct ehci_qh {
    struct usb_device *dev;
    struct usb_host_endpoint *ep;
    struct urb *urb;
    struct list_head node;
    struct ehci_qh_hw *hw;
    dma_addr_t qh_dma;
    bool clearing_tt;
    u8 ping;
    uint16_t period, phase;
    uint8_t smask, cmask;
    uint32_t start_ns, complete_ns, tt_ns;
};
struct ehci_hcd {
    struct pci_dev *pdev;
    volatile uint8_t *mapping, *operational;
    unsigned mapping_bytes;
    struct ehci_dma *dma;
    uint64_t dma_phys;
    struct list_head async, intr_qh_list, retired;
    unsigned long port_c_reset, port_c_suspend;
    spinlock_t lock;
    uint8_t port_count;
    bool per_port_power, failed;
};
static inline struct ehci_hcd *hcd_to_ehci(struct usb_hcd *hcd)
{
    return (struct ehci_hcd *)hcd->hcd_priv;
}
static inline struct usb_hcd *ehci_to_hcd(struct ehci_hcd *controller)
{
    return container_of((void *)controller, struct usb_hcd, hcd_priv);
}

/** @brief Read an EHCI operational register through its retained UC mapping. */
uint32_t ehci_read(struct ehci_hcd *controller, unsigned offset);
/** @brief Write an EHCI operational register; controller and MMIO stay owned. */
void ehci_write(struct ehci_hcd *controller, unsigned offset, uint32_t value);

/** @brief Wait for masked register bits, returning ETIMEDOUT on bounded expiry. */
int ehci_wait(struct ehci_hcd *controller, unsigned offset, uint32_t mask,
               uint32_t wanted, unsigned milliseconds);
/** @brief Translate an owned schedule/data byte, rejecting unrelated pointers. */
uint32_t ehci_bus(const struct ehci_hcd *controller, const void *pointer);
int ehci_halt(struct ehci_hcd *ehci);
/** @brief Initialize a detached endpoint QH with speed/TT routing and DATA0. */
void ehci_qh_prepare(struct ehci_qh_hw *qh, const struct usb_device *device,
                     uint8_t endpoint, uint16_t packet, bool control);
/** @brief Stop/start a hardware schedule and prove the matching status first. */
int ehci_schedule_enable(struct ehci_hcd *controller, bool periodic, bool enabled);
int ehci_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags);
int ehci_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status);
/** @brief Initialize controller-owned asynchronous/periodic schedules before RUN. */
void ehci_schedule_init(struct ehci_hcd *controller);
/** @brief Rebuild periodic endpoint links with the hardware schedule fully stopped. */
int ehci_periodic_rebuild(struct ehci_hcd *controller);
int ehci_hub_status_data(struct usb_hcd *hcd, char *buf);
int ehci_hub_control(struct usb_hcd *hcd, u16 request, u16 value, u16 index, char *buf, u16 len);
void ehci_scan_async(struct ehci_hcd *ehci);
void ehci_free_async(struct ehci_hcd *ehci);
void ehci_clear_tt_buffer_complete(struct usb_hcd *hcd, struct usb_host_endpoint *ep);
/** @brief Reserve bounded HS and single-TT periodic time without mutating state. */
int ehci_bandwidth_admit(const struct ehci_hcd *controller,
                         const struct usb_device *device, const struct usb_host_endpoint *endpoint,
                         struct ehci_bandwidth *result);
int ehci_qh_schedule(struct ehci_hcd *ehci, struct ehci_qh *qh);
void ehci_endpoint_reset(struct usb_hcd *hcd, struct usb_host_endpoint *ep);
void ehci_endpoint_disable(struct usb_hcd *hcd, struct usb_host_endpoint *ep);
void ehci_scan_intr(struct ehci_hcd *controller);
#endif
