/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/console.h>
#include <reliefnt/export.h>
#include <reliefnt/heap.h>
#include <reliefnt/lock.h>
#include <reliefnt/net_device.h>
#include <reliefnt/time.h>
#include <reliefnt/usb.h>

#define FRAME_QUEUE_SIZE 64u
#define CHECK_LINK_TICKS (RELIEFNT_TICK_HZ / 4u)

struct ethernet_frame {
    uint16_t length;
    uint8_t bytes[RTL8153_ETH_MAX];
};

struct frame_queue {
    unsigned head, count;
    struct ethernet_frame packets[FRAME_QUEUE_SIZE];
};

struct rtl8153 {
    struct usb_device *usb;
    struct usb_host *host;
    struct kernel_spinlock lock;
    struct frame_queue rx, tx;
    uint32_t ifindex;
    uint64_t last_link_poll;
    uint16_t link;
    uint8_t mac[6];
    bool sampled, rx_error;
};

bool rtl8153_usb_id(const struct usb_device *usb)
{
    return (usb->vendor == 0x0bda && (usb->product == 0x8153 || usb->product == 0x8053)) ||
        (usb->vendor == 0x2357 && usb->product == 0x0601); /* TP-Link UE300 */
}
EXPORT_SYMBOL(rtl8153_usb_id);

bool rtl8153_interface(const struct usb_device *usb, const struct usb_config_interface *i)
{
    return rtl8153_usb_id(usb) && usb->speed != USB_SPEED_LOW &&
        i->class_code == 0xff && !i->unsupported_endpoint &&
        (i->in.address & 0x80u) && i->in.max_packet &&
        i->out.address && !(i->out.address & 0x80u) && i->out.max_packet &&
        i->endpoint_count == (i->interrupt.address ? 3u : 2u);
}
EXPORT_SYMBOL(rtl8153_interface);

static bool present(const struct rtl8153 *nic)
{
    return !__atomic_load_n(&nic->usb->disconnected, __ATOMIC_ACQUIRE);
}

static int is_ready(void *context)
{
    const struct rtl8153 *nic = context;
    return present(nic) && (__atomic_load_n(&nic->link, __ATOMIC_ACQUIRE) & RTL8153_LINK_UP);
}

static const uint8_t *get_mac(void *context)
{
    return ((const struct rtl8153 *)context)->mac;
}

static void get_info(void *context, struct e1000_info *out)
{
    const struct rtl8153 *nic = context;
    const struct usb_device *usb = nic->usb;
    *out = (struct e1000_info){.present=present(nic), .active=is_ready(context) != 0,
        .vendor_id=usb->vendor, .device_id=usb->product,
        .bus=usb->bus, .slot=usb->slot, .function=usb->function,
        .bus_type=RELIEFNT_NETDEV_BUS_USB};
    __builtin_memcpy(out->mac, nic->mac, sizeof(out->mac));
}

static bool enqueue(struct frame_queue *queue, const void *frame, uint32_t length)
{
    if (queue->count == FRAME_QUEUE_SIZE) return false;
    struct ethernet_frame *packet = &queue->packets[(queue->head + queue->count) % FRAME_QUEUE_SIZE];
    packet->length = (uint16_t)length;
    __builtin_memcpy(packet->bytes, frame, length);
    ++queue->count;
    return true;
}

static void drop_front(struct frame_queue *queue)
{
    queue->head = (queue->head + 1u) % FRAME_QUEUE_SIZE;
    --queue->count;
}

static int send_frame(void *context, const void *frame, uint32_t length)
{
    struct rtl8153 *nic = context;
    if (!frame) return -EINVAL;
    if (length < RTL8153_ETH_MIN || length > RTL8153_ETH_MAX) return -EMSGSIZE;
    uint64_t flags;
    kernel_spin_lock_irqsave(&nic->lock, &flags);
    int rc = !is_ready(nic) ? -ENETDOWN :
             enqueue(&nic->tx, frame, length) ? 0 : -ENOBUFS;
    kernel_spin_unlock_irqrestore(&nic->lock, flags);
    if (!rc) usb_host_request_service(nic->host);
    return rc;
}

static int poll_frame(void *context, void *frame, uint32_t capacity, uint32_t *length)
{
    struct rtl8153 *nic = context;
    if (!frame || !length) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&nic->lock, &flags);
    int result = 0;
    *length = 0;
    if (is_ready(nic) && nic->rx.count) {
        const struct ethernet_frame *packet = &nic->rx.packets[nic->rx.head];
        if (packet->length <= capacity) {
            __builtin_memcpy(frame, packet->bytes, packet->length);
            *length = packet->length;
            result = 1;
        } else result = -EMSGSIZE;
        drop_front(&nic->rx);
    } else if (nic->rx_error) {
        nic->rx_error = false;
        result = -EBADMSG;
    }
    kernel_spin_unlock_irqrestore(&nic->lock, flags);
    return result;
}

static const struct reliefnt_netdev_ops ethernet_ops = {
    .version=RELIEFNT_NETDEV_OPS_VERSION, .struct_size=sizeof(ethernet_ops),
    .is_ready=is_ready, .mac=get_mac, .send=send_frame, .poll=poll_frame, .get_info=get_info,
};

int rtl8153_attach(struct usb_device *usb, struct usb_host *host, void (*delay_ms)(unsigned),
                   struct rtl8153 **out)
{
    *out = NULL;
    struct rtl8153 *nic = kernel_malloc(sizeof(*nic));
    if (!nic) return -ENOMEM;
    __builtin_memset(nic, 0, sizeof(*nic));
    nic->usb = usb;
    nic->host = host;
    kernel_spin_init(&nic->lock);
    uint16_t revision;
    int rc = rtl8153_start(usb, delay_ms, nic->mac, &revision);
    if (!rc) rc = netdev_hotplug_attach(&ethernet_ops, nic, &nic->ifindex);
    if (rc) {
        console_warn("[rtl8153] USB %04x:%04x revision=%04x probe error=%d\n",
                     usb->vendor, usb->product, revision, rc);
        kernel_free(nic);
        return rc;
    }
    *out = nic;
    netdev_rx_notify(nic->ifindex);
    console_info("[rtl8153] USB %04x:%04x revision=%04x ifindex=%u\n",
                 usb->vendor, usb->product, revision, nic->ifindex);
    return 0;
}
EXPORT_SYMBOL(rtl8153_attach);

int rtl8153_detach(struct rtl8153 *nic)
{
    if (!nic || !nic->ifindex) return 0;
    int rc = netdev_hotplug_detach(nic->ifindex);
    if (!rc) nic->ifindex = 0;
    return rc;
}
EXPORT_SYMBOL(rtl8153_detach);

void rtl8153_release(struct rtl8153 *nic)
{
    kernel_free(nic);
}
EXPORT_SYMBOL(rtl8153_release);

bool rtl8153_link_poll(struct rtl8153 *nic, uint64_t now)
{
    if (!present(nic)) return false;
    if (nic->sampled && now - nic->last_link_poll < CHECK_LINK_TICKS)
        return is_ready(nic);
    nic->sampled = true;
    nic->last_link_poll = now;
    uint16_t status;
    uint16_t previous = __atomic_load_n(&nic->link, __ATOMIC_ACQUIRE);
    int rc = rtl8153_read_link(nic->usb, previous, &status);
    if (rc) status = 0;
    uint64_t flags;
    kernel_spin_lock_irqsave(&nic->lock, &flags);
    __atomic_store_n(&nic->link, status, __ATOMIC_RELEASE);
    if (!(status & RTL8153_LINK_UP) && (previous & RTL8153_LINK_UP)) {
        nic->rx.count = 0;
        nic->tx.count = 0;
        nic->rx_error = false;
    }
    kernel_spin_unlock_irqrestore(&nic->lock, flags);
    if ((previous ^ status) & RTL8153_LINK_UP) netdev_hotplug_carrier_changed(nic->ifindex);
    if (previous != status && ((previous | status) & RTL8153_LINK_UP)) {
        unsigned speed = status & RTL8153_SPEED_1000 ? 1000u :
            status & RTL8153_SPEED_100 ? 100u : status & RTL8153_SPEED_10 ? 10u : 0u;
        console_info("[rtl8153] ifindex=%u carrier=%u speed=%u error=%d\n",
                     nic->ifindex, (status & RTL8153_LINK_UP) != 0, speed, rc);
    }
    return (status & RTL8153_LINK_UP) != 0;
}
EXPORT_SYMBOL(rtl8153_link_poll);

void rtl8153_receive(struct rtl8153 *nic, const uint8_t *data, uint32_t bytes)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&nic->lock, &flags);
    bool work = false;
    if (is_ready(nic)) {
        uint32_t cursor = 0, length;
        const uint8_t *frame;
        int rc;
        while ((rc = rtl8153_rx_next(data, bytes, &cursor, &frame, &length)) > 0) {
            work = true;
            if (!enqueue(&nic->rx, frame, length)) {
                nic->rx_error = true;
                break;
            }
        }
        if (rc < 0) {
            nic->rx_error = true;
            work = true;
        }
    }
    kernel_spin_unlock_irqrestore(&nic->lock, flags);
    if (work) netdev_rx_notify(nic->ifindex);
}
EXPORT_SYMBOL(rtl8153_receive);

uint32_t rtl8153_transmit(struct rtl8153 *nic, uint8_t *data, uint32_t capacity)
{
    uint64_t flags;
    uint32_t cursor = 0;
    kernel_spin_lock_irqsave(&nic->lock, &flags);
    while (is_ready(nic) && nic->tx.count) {
        const struct ethernet_frame *packet = &nic->tx.packets[nic->tx.head];
        uint32_t next = rtl8153_tx_append(data, capacity, cursor, packet->bytes, packet->length);
        if (!next) break;
        drop_front(&nic->tx);
        cursor = next;
    }
    kernel_spin_unlock_irqrestore(&nic->lock, flags);
    return cursor;
}
EXPORT_SYMBOL(rtl8153_transmit);
