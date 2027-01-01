/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_XHCI_H
#define __LINUX_XHCI_H

#include <linux/types.h>
#include <linux/usb/hub.h>
#include <linux/usb/hcd.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/spinlock.h>
#include <linux/iopoll.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/module.h>
#include <linux/errno.h>

#define XHCI_TD_MAX_TRBS (XHCI_RING_COUNT - 1u)
#define XHCI_TRB_CYCLE 1u
#define XHCI_TRB_CHAIN (1u << 4)
#define XHCI_TRB_TYPE(t) ((u32)(t) << 10)
#define XHCI_TRB_LINK 6u
#define XHCI_EVENT_TRANSFER 32u
#define XHCI_EVENT_COMMAND 33u
#define XHCI_STATUS 0x04u
#define XHCI_STATUS_FATAL (BIT(2) | BIT(12))
#define XHCI_MAX_PORTS 255u
#define XHCI_ENDPOINTS 32u
#define XHCI_RING_COUNT 64u
#define XHCI_EVENT_COUNT 256u
struct xhci_trb { u32 lo, hi, status, control; };
struct xhci_ring {
    volatile struct xhci_trb *trbs;
    u64 dma;
    u32 count, producer, consumer, used;
    u8 cycle;
    bool quarantined;
};
struct xhci_pending {
    u64 trbs[XHCI_TD_MAX_TRBS];
    u32 trb_lengths[XHCI_TD_MAX_TRBS];
    u32 length;
    u8 count, event_type, slot, endpoint;
};
struct xhci_completion {
    struct xhci_pending pending;
    u32 actual;
    int result;
    bool control, input, short_seen, done, recovery;
};
struct xhci_port_cap {
    u16 valid_speeds;
    u8 major, minor, slot_type, speeds[16], psi_count;
    u64 rates[16];
    /* Exact capability dwords, in hardware order; no dwords for PSIC=0. */
    u32 psi[15];
};
struct xhci_stop_state { bool failed, stopped; };
struct xhci_dma {
    struct device *dev;
    u64 physical;
    u32 pages;
    void *cpu;
};
struct xhci_hub;
struct xhci_port {
    __le32 __iomem *addr;
    unsigned int hw_portnum, hcd_portnum;
    struct xhci_hub *rhub;
    struct xhci_port_cap *port_cap;
};

struct xhci_hub {
    struct xhci_port **ports;
    unsigned int num_ports;
    struct usb_hcd *hcd;
    u8 maj_rev, min_rev;
};

struct xhci_virt_ep {
    struct xhci_virt_device *vdev;
    unsigned int ep_index;
    struct xhci_ring *ring, *new_ring;
    struct usb_host_endpoint *ep, *new_ep;
    struct list_head td_list;
    unsigned int ep_state;
};
#define SET_DEQ_PENDING BIT(0)
#define EP_HALTED BIT(1)

struct xhci_virt_device {
    int slot_id;
    struct usb_device *udev;
    struct xhci_dma in_ctx, out_ctx;
    struct xhci_virt_ep eps[31];
    struct xhci_port *rhub_port;
    u32 add_flags, drop_flags;
    u8 speed_id;
};

struct xhci_hcd {
    struct pci_dev *pdev;
    struct usb_hcd *main_hcd, *shared_hcd;
    spinlock_t lock;
    u64 dma_mask;
    u8 __iomem *mapping;
    u32 mapping_bytes, operational, runtime, doorbells;
    u8 max_ports, max_slots, stride, event_cycle;
    u32 event_index;
    struct xhci_port_cap port_caps[XHCI_MAX_PORTS];
    struct xhci_port *hw_ports;
    struct xhci_hub usb2_rhub, usb3_rhub;
    struct xhci_dma dcbaa, commands, events, erst, scratch_array, scratch_pages;
    struct xhci_ring command_ring;
    struct list_head cmd_list, giveback;
    bool owned, per_port_power;
    struct xhci_stop_state stop;
    struct xhci_virt_device *devs[256];
};

static inline struct xhci_hcd *hcd_to_xhci(struct usb_hcd *hcd)
{
    if (!usb_hcd_is_primary_hcd(hcd)) hcd = hcd->primary_hcd;
    return (struct xhci_hcd *)hcd->hcd_priv;
}
static inline struct usb_hcd *xhci_to_hcd(struct xhci_hcd *xhci)
{
    return xhci->main_hcd;
}
static inline struct xhci_hub *xhci_get_rhub(struct usb_hcd *hcd)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    return hcd->speed == HCD_USB2 ? &xhci->usb2_rhub : &xhci->usb3_rhub;
}
static inline unsigned int xhci_get_endpoint_index(const struct usb_endpoint_descriptor *ep)
{
    if (usb_endpoint_xfer_control(ep)) return usb_endpoint_num(ep) * 2;
    return usb_endpoint_num(ep) * 2 - (usb_endpoint_dir_out(ep) ? 1 : 0);
}

/* Validated mandatory register ranges, all relative to BAR0 and half-open. */
struct xhci_geometry {
    u32 operational, port_end, doorbells, doorbell_end, runtime, runtime_end, bar_bytes;
};

int xhci_ring_init(struct xhci_ring *ring, volatile struct xhci_trb *trbs,
                   u64 dma, u32 count);
int xhci_ring_submit(struct xhci_ring *ring, const struct xhci_trb *trbs,
                     unsigned count, struct xhci_pending *pending);
int xhci_ring_reclaim(struct xhci_ring *ring, unsigned count, bool stopped);
void xhci_ring_quarantine(struct xhci_ring *ring);
bool xhci_event_match(const struct xhci_pending *pending, const struct xhci_trb *event);
bool xhci_complete_event(struct xhci_completion *completion, const struct xhci_trb *event);
int xhci_build_control(const u8 *setup, u64 data_dma, u16 length,
                       struct xhci_trb *trbs, unsigned *count);
int xhci_build_normal(u64 data_dma, u32 length, bool input, struct xhci_trb *trb);
u32 xhci_boundary_chunk(u64 address, u32 remaining);
int xhci_context_address(u32 *context, u32 bytes, unsigned stride,
                         u8 speed_id, u8 root_port, u16 packet,
                         u64 endpoint_ring);
int xhci_context_endpoint(u32 *context, u32 bytes, unsigned stride,
                          u8 speed, const struct usb_host_endpoint *endpoint,
                          bool interrupt, u64 endpoint_ring);
int xhci_scratchpad_layout(u64 *dcbaa, u64 *array, u32 count,
                           u64 array_dma, u64 pages_dma, bool ac64);
int xhci_protocol_parse(const volatile u32 *registers, u32 bytes,
                        u32 first, u8 max_ports, struct xhci_port_cap *ports);
typedef int (*xhci_firmware_reader)(void *context, u32 offset, u32 *value);
typedef int (*xhci_firmware_writer8)(void *context, u32 offset, u8 value);
typedef int (*xhci_firmware_writer32)(void *context, u32 offset, u32 value);
int xhci_firmware_extent(xhci_firmware_reader read, void *context,
                         const struct xhci_geometry *geometry, u32 hcc,
                         u32 *legacy, u32 *extent);
int xhci_firmware_handoff(xhci_firmware_reader read, xhci_firmware_writer8 write8,
                          xhci_firmware_writer32 write32, void *context,
                          u32 legacy, bool *acquired);

u32 xhci_read(struct xhci_hcd *xhci, u32 offset);
int xhci_mmio_address(volatile u8 *mapping, u32 offset, u64 value, bool ac64);
int xhci_geometry_init(u32 cap_length, u32 hcs, u32 doorbells,
                       u32 runtime, u32 bar_bytes, struct xhci_geometry *geometry);
void xhci_write(struct xhci_hcd *xhci, u32 offset, u32 value);
void xhci_write64(struct xhci_hcd *xhci, u32 offset, u64 value);
int xhci_wait(struct xhci_hcd *xhci, u32 offset, u32 mask,
              u32 value, unsigned milliseconds);
int xhci_dma_alloc(struct xhci_hcd *xhci, struct xhci_dma *dma, u32 pages);
void xhci_dma_release(struct xhci_dma *dma);
int xhci_halt(struct xhci_hcd *xhci);
int xhci_start_rings(struct xhci_hcd *xhci);
void xhci_events(struct xhci_hcd *xhci);
int xhci_command(struct xhci_hcd *xhci, struct xhci_trb trb, u8 *slot);
extern const struct hc_driver xhci_hc_driver;
int xhci_setup_port_arrays(struct xhci_hcd *xhci);
void xhci_free_port_arrays(struct xhci_hcd *xhci);
int xhci_hub_status_data(struct usb_hcd *hcd, char *buf);
int xhci_hub_control(struct usb_hcd *hcd, u16 type, u16 value, u16 index, char *buf, u16 len);
int xhci_alloc_dev(struct usb_hcd *hcd, struct usb_device *udev);
void xhci_free_dev(struct usb_hcd *hcd, struct usb_device *udev);
void xhci_free_virt_device(struct xhci_hcd *xhci, unsigned int slot_id);
int xhci_address_device(struct usb_hcd *hcd, struct usb_device *udev, unsigned int timeout);
int xhci_enable_device(struct usb_hcd *hcd, struct usb_device *udev);
int xhci_update_hub_device(struct usb_hcd *hcd, struct usb_device *udev, struct usb_tt *tt, gfp_t flags);
int xhci_add_endpoint(struct usb_hcd *hcd, struct usb_device *udev, struct usb_host_endpoint *ep);
int xhci_drop_endpoint(struct usb_hcd *hcd, struct usb_device *udev, struct usb_host_endpoint *ep);
int xhci_check_bandwidth(struct usb_hcd *hcd, struct usb_device *udev);
void xhci_reset_bandwidth(struct usb_hcd *hcd, struct usb_device *udev);
void xhci_endpoint_reset(struct usb_hcd *hcd, struct usb_host_endpoint *ep);
int xhci_urb_enqueue(struct usb_hcd *hcd, struct urb *urb, gfp_t flags);
int xhci_urb_dequeue(struct usb_hcd *hcd, struct urb *urb, int status);
void xhci_handle_transfer(struct xhci_hcd *xhci, const struct xhci_trb *event);
void xhci_giveback_urbs(struct xhci_hcd *xhci);
#endif
