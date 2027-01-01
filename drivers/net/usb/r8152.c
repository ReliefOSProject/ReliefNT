/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/compiler.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/workqueue.h>

#define RTL8153_RX_BYTES (16u * 1024u)
#define RTL8153_ETH_MIN 14u
#define RTL8153_ETH_MAX 1522u
#define RTL8153_TX_TIMEOUT_MS 2000u
#define RTL8153_RX_RETRY_MS 250u

enum rtl8153_media_status {
    RTL8153_FULL_DUPLEX = 1u,
    RTL8153_LINK_UP = 2u,
    RTL8153_SPEED_10 = 4u,
    RTL8153_SPEED_100 = 8u,
    RTL8153_SPEED_1000 = 16u,
};


/*
 * Register protocol and revision IDs documented by Linux v6.12 r8152.
 * This implementation uses the adapter's autoloaded PHY configuration and
 * keeps USB link power management and checksum/VLAN offloads disabled.
 */
enum {
    BANK_USB = 0, BANK_PLA = 0x100,
    PLA_IDR = 0xc000, PLA_RCR = 0xc010, PLA_RMS = 0xc016,
    PLA_RXFIFO0 = 0xc0a0, PLA_RXFIFO1 = 0xc0a4, PLA_RXFIFO2 = 0xc0a8,
    PLA_FMC = 0xc0b4, PLA_TEREDO = 0xc0bc, PLA_MAR = 0xcd00, PLA_BACKUP = 0xd000,
    PLA_REALWOW = 0xd2e8, PLA_TEREDO_TIMER = 0xd2cc, PLA_BOOT = 0xe004,
    PLA_MAC_PWR3 = 0xe0cc, PLA_MAC_PWR4 = 0xe0ce, PLA_WDT6 = 0xe428,
    PLA_TCR0 = 0xe610, PLA_TCR1 = 0xe612, PLA_MTPS = 0xe615, PLA_TXFIFO = 0xe618,
    PLA_CR = 0xe813, PLA_CRWECR = 0xe81c, PLA_OOB = 0xe84f, PLA_CPCR = 0xe854,
    PLA_MISC1 = 0xe85a, PLA_GPHY_BASE = 0xe86c, PLA_SFF7 = 0xe8de, PLA_PHY = 0xe908,
    USB_U2P3 = 0xb460, USB_MISC2 = 0xcfff, USB_LPM_CONFIG = 0xcfd8,
    USB_RX_BUF_THRESHOLD = 0xd40c,
    USB_CTRL = 0xd406, USB_RX_TIMEOUT = 0xd42c, USB_RX_SIZE = 0xd42e,
    USB_RX_EXTRA_TIMEOUT = 0xd432, USB_RXDMA = 0xd437, USB_TOLERANCE = 0xd490,
    USB_BMU_RESET = 0xd4b0, USB_POWER_CUT = 0xd80a, USB_MISC0 = 0xd81a,
    PHY_BMCR = 0xa400, PHY_ADVERTISE = 0xa408, PHY_CTRL1000 = 0xa412,
    PHY_STATE = 0xa420, PHY_POWER = 0xa430, PHY_ADC = 0xbc06,
};

struct registers {
    struct usb_device *usb;
    int error;
};

static void control(struct registers *r, uint8_t type, uint16_t address,
                    uint16_t bank_and_mask, uint8_t *data, uint16_t length)
{
    if (r->error) return;
    unsigned int pipe = (type & USB_DIR_IN) ? usb_rcvctrlpipe(r->usb, 0) :
                                              usb_sndctrlpipe(r->usb, 0);
    /* The host may DMA the transfer buffer. Never pass a stack address. */
    u8 *buf = kmalloc(length, GFP_KERNEL);
    if (!buf) {
        r->error = -ENOMEM;
        return;
    }
    if (!(type & USB_DIR_IN)) memcpy(buf, data, length);
    int ret = usb_control_msg(r->usb, pipe, 5, type, address, bank_and_mask, buf,
                              length, USB_CTRL_GET_TIMEOUT);
    if (ret != length) r->error = ret < 0 ? ret : -EPROTO;
    else if (type & USB_DIR_IN) memcpy(data, buf, length);
    kfree(buf);
}

static uint32_t read_reg(struct registers *r, uint16_t bank, uint16_t address, unsigned width)
{
    uint8_t data[4] = {0};
    unsigned shift = address & 3u;
    /* Byte reads use the full dword. Word reads select both byte lanes. */
    uint16_t lanes = width == 2 ? (uint16_t)(0x33u << shift) : 0;
    control(r, 0xc0, address & ~3u, bank | lanes, data, sizeof(data));
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= (uint32_t)data[shift + i] << (8u * i);
    return value;
}

static void write_reg(struct registers *r, uint16_t bank, uint16_t address,
                      unsigned width, uint32_t value)
{
    uint8_t data[4] = {0};
    unsigned shift = address & 3u;
    unsigned mask = ((1u << width) - 1u) << shift;
    for (unsigned i = 0; i < width; ++i)
        data[shift + i] = (uint8_t)(value >> (8u * i));
    control(r, 0x40, address & ~3u, bank | mask | (mask << 4), data, sizeof(data));
}

static void modify(struct registers *r, uint16_t bank, uint16_t address,
                   unsigned width, uint32_t clear, uint32_t set)
{
    uint32_t old = read_reg(r, bank, address, width);
    uint32_t value = (old & ~clear) | set;
    if (value != old) write_reg(r, bank, address, width, value);
}

static void wait_bits(struct registers *r, uint16_t address, unsigned width,
                      uint16_t mask, uint16_t expected)
{
    for (unsigned attempt = 0; attempt < 100 && !r->error; ++attempt) {
        if ((read_reg(r, BANK_PLA, address, width) & mask) == expected) return;
        if (!r->error) msleep(2);
    }
    if (!r->error) r->error = -ETIMEDOUT;
}

static void reset_mac(struct registers *r)
{
    write_reg(r, BANK_PLA, PLA_CR, 1, 0x10);
    wait_bits(r, PLA_CR, 1, 0x10, 0);
}

static bool valid_mac(const uint8_t *mac)
{
    uint8_t nonzero = 0;
    for (unsigned i = 0; i < 6; ++i) nonzero |= mac[i];
    return nonzero && !(mac[0] & 1u);
}

static void configure_mac(struct registers *r, uint8_t mac[6])
{
    uint8_t address[8] = {0};
    control(r, 0xc0, PLA_BACKUP, BANK_PLA, address, sizeof(address));
    if (!r->error && !valid_mac(address))
        control(r, 0xc0, PLA_IDR, BANK_PLA, address, sizeof(address));
    if (!r->error && !valid_mac(address)) r->error = -EADDRNOTAVAIL;
    if (r->error) return;
    __builtin_memcpy(mac, address, 6);

    write_reg(r, BANK_PLA, PLA_CRWECR, 1, 0xc0);
    control(r, 0x40, PLA_IDR, BANK_PLA | 0xff, address, 4);
    control(r, 0x40, PLA_IDR + 4, BANK_PLA | 0x33, address + 4, 4);
    int primary = r->error;
    r->error = 0;
    write_reg(r, BANK_PLA, PLA_CRWECR, 1, 0);
    if (primary) r->error = primary;
}

static void configure_phy(struct registers *r, uint16_t revision)
{
    /* Select the PHY OCP window and bring the MII out of isolation and power-down. */
    if (revision == 0x5c00 || revision == 0x5c10 || revision == 0x5c20) {
        write_reg(r, BANK_PLA, PLA_GPHY_BASE, 2, PHY_ADC & 0xf000);
        write_reg(r, BANK_PLA, (PHY_ADC & 0xfff) | 0xb000, 2, 0x1c0);
    }
    write_reg(r, BANK_PLA, PLA_GPHY_BASE, 2, 0xa000);
    modify(r, BANK_PLA, (PHY_BMCR & 0xfff) | 0xb000, 2, 0x0c00, 0);
    wait_bits(r, (PHY_STATE & 0xfff) | 0xb000, 2, 7, 3);
    modify(r, BANK_PLA, (PHY_POWER & 0xfff) | 0xb000, 2, 4, 0);
}

static void negotiate(struct registers *r)
{
    write_reg(r, BANK_PLA, PLA_GPHY_BASE, 2, 0xa000);
    modify(r, BANK_PLA, (PHY_ADVERTISE & 0xfff) | 0xb000, 2, 0x1f, 0x1e1);
    modify(r, BANK_PLA, (PHY_CTRL1000 & 0xfff) | 0xb000, 2, 0x100, 0x200);
    modify(r, BANK_PLA, (PHY_BMCR & 0xfff) | 0xb000, 2, 0x0c00, 0x1200);
}

static int rtl8153_start(struct usb_device *usb,
                  uint8_t mac[6], uint16_t *revision)
{
    struct registers r = {.usb=usb};
    *revision = (uint16_t)(read_reg(&r, BANK_PLA, PLA_TCR1, 2) & 0x7cf0);
    if (r.error) return r.error;
    bool generation_b = *revision == 0x6000 || *revision == 0x6010;
    if (!generation_b && (*revision != 0x5c00 && *revision != 0x5c10 &&
                          *revision != 0x5c20 && *revision != 0x5c30))
        return -EOPNOTSUPP;

    wait_bits(&r, PLA_BOOT, 2, 2, 2);
    if (generation_b) modify(&r, BANK_USB, USB_LPM_CONFIG, 2, 1, 0);
    else {
        write_reg(&r, BANK_USB, USB_TOLERANCE, 4, 0);
        write_reg(&r, BANK_USB, USB_TOLERANCE + 4, 2, 0);
    }
    modify(&r, BANK_USB, USB_U2P3, 2, 1, 0);
    modify(&r, BANK_USB, USB_POWER_CUT, 2, generation_b ? 0x31 : 9, 0);
    if (generation_b) modify(&r, BANK_USB, USB_MISC2, 1, 1, 0);
    modify(&r, BANK_USB, USB_MISC0, 2, 1, 0);
    configure_phy(&r, *revision);

    modify(&r, BANK_PLA, PLA_MISC1, 2, 0, 8);
    if (generation_b) write_reg(&r, BANK_PLA, PLA_TEREDO, 1, 0xff);
    else modify(&r, BANK_PLA, PLA_TEREDO, 2, 0x80ff, 0);
    write_reg(&r, BANK_PLA, PLA_WDT6, 2, 0x10);
    write_reg(&r, BANK_PLA, PLA_REALWOW, 2, 0);
    write_reg(&r, BANK_PLA, PLA_TEREDO_TIMER, 4, 0);
    modify(&r, BANK_PLA, PLA_RCR, 4, 0xf, 0);
    reset_mac(&r);
    modify(&r, BANK_USB, USB_BMU_RESET, 1, 3, 0);
    modify(&r, BANK_USB, USB_BMU_RESET, 1, 0, 3);
    modify(&r, BANK_PLA, PLA_OOB, 1, 0x80, 0);
    modify(&r, BANK_PLA, PLA_SFF7, 2, 0x4000, 0);
    wait_bits(&r, PLA_OOB, 1, 2, 2);
    modify(&r, BANK_PLA, PLA_SFF7, 2, 0, 0x8000);
    wait_bits(&r, PLA_OOB, 1, 2, 2);
    modify(&r, BANK_PLA, PLA_CPCR, 2, 0x40, 0);
    write_reg(&r, BANK_PLA, PLA_RMS, 2, RTL8153_ETH_MAX + 4u);
    write_reg(&r, BANK_PLA, PLA_MTPS, 1, 192);
    modify(&r, BANK_PLA, PLA_TCR0, 2, 0, 0x80);
    reset_mac(&r);
    write_reg(&r, BANK_PLA, PLA_RXFIFO0, 4, 0x00080002);
    write_reg(&r, BANK_PLA, PLA_RXFIFO1, 2, 0xa0);
    write_reg(&r, BANK_PLA, PLA_RXFIFO2, 2, 0x110);
    write_reg(&r, BANK_PLA, PLA_TXFIFO, 4, 0x01000008);
    if (generation_b) {
        write_reg(&r, BANK_USB, USB_RX_BUF_THRESHOLD, 4, 0x00010001);
        modify(&r, BANK_PLA, PLA_MAC_PWR3, 2, 0x4000, 0);
    }

    configure_mac(&r, mac);
    /* Use the multicast hash's all-ones setting for IPv6 and multicast sockets.
     * Ordinary unicast, multicast and broadcast are enabled; promiscuous is off. */
    write_reg(&r, BANK_PLA, PLA_MAR, 4, 0xffffffff);
    write_reg(&r, BANK_PLA, PLA_MAR + 4, 4, 0xffffffff);
    modify(&r, BANK_PLA, PLA_FMC, 2, 1, 0);
    modify(&r, BANK_PLA, PLA_FMC, 2, 0, 1);
    modify(&r, BANK_PLA, PLA_RCR, 4, 0xf, 0xe);
    modify(&r, BANK_USB, USB_CTRL, 2, 0x98, 0);
    const unsigned reserved = RTL8153_ETH_MAX + 4u + 24u + 8u;
    write_reg(&r, BANK_USB, USB_RX_SIZE, 2, (RTL8153_RX_BYTES - reserved) / (generation_b ? 8u : 4u));
    write_reg(&r, BANK_USB, USB_RX_TIMEOUT, 2, generation_b ? 16u :
              (usb->speed >= USB_SPEED_SUPER ? 85000u : 250000u) / 8u);
    if (generation_b) write_reg(&r, BANK_USB, USB_RX_EXTRA_TIMEOUT, 2, 15000u / 8u);
    modify(&r, BANK_PLA, PLA_CR, 1, 0, 0x0c);
    if (generation_b) write_reg(&r, BANK_USB, USB_RXDMA, 1, 3);
    modify(&r, BANK_PLA, PLA_MISC1, 2, 8, 0);
    negotiate(&r);
    return r.error;
}

static int rtl8153_read_link(struct usb_device *usb, uint16_t previous, uint16_t *status)
{
    struct registers r = {.usb=usb};
    *status = (uint16_t)read_reg(&r, BANK_PLA, PLA_PHY, 2);
    if (!r.error && *status == 0xffff) return -EIO;
    *status &= 0x1fu;
    if ((*status & RTL8153_LINK_UP) && *status != previous) {
        bool half_duplex = (*status & (RTL8153_SPEED_10 | RTL8153_SPEED_100)) &&
            !(*status & RTL8153_FULL_DUPLEX);
        modify(&r, BANK_PLA, PLA_TCR1, 2, 0x0308, half_duplex ? 0x0200 : 0x0300);
        modify(&r, BANK_PLA, PLA_MAC_PWR4, 2, 0x0100, half_duplex ? 0 : 0x0100);
    }
    return r.error;
}

#define RX_DESCRIPTOR 24u
#define TX_DESCRIPTOR 8u
#define ETH_FCS 4u
#define ETH_MIN_NO_FCS 60u

static int rtl8153_rx_next(const uint8_t *data, uint32_t bytes, uint32_t *cursor,
                    const uint8_t **frame, uint32_t *length)
{
    if (*cursor == bytes) return 0;
    if (*cursor > bytes || bytes - *cursor < RX_DESCRIPTOR) return -EBADMSG;
    const uint8_t *desc = data + *cursor;
    uint32_t wire = desc[0] | (uint32_t)(desc[1] & 0x7f) << 8;
    uint32_t available = bytes - *cursor - RX_DESCRIPTOR;
    if (wire < ETH_MIN_NO_FCS + ETH_FCS || wire > RTL8153_ETH_MAX + ETH_FCS ||
        wire > available)
        return -EBADMSG;
    uint32_t end = *cursor + RX_DESCRIPTOR + wire;
    uint32_t padding = (8u - (end & 7u)) & 7u;
    *cursor = padding < bytes - end ? end + padding : bytes;
    *frame = desc + RX_DESCRIPTOR;
    *length = wire - ETH_FCS;
    return 1;
}

static uint32_t rtl8153_tx_append(uint8_t *data, uint32_t bytes, uint32_t cursor,
                           const uint8_t *frame, uint32_t length)
{
    if (length < RTL8153_ETH_MIN || length > RTL8153_ETH_MAX || cursor > bytes)
        return 0;
    uint32_t padding = (4u - (cursor & 3u)) & 3u;
    uint32_t wire = length < ETH_MIN_NO_FCS ? ETH_MIN_NO_FCS : length;
    if (bytes - cursor < padding + TX_DESCRIPTOR + wire) return 0;
    __builtin_memset(data + cursor, 0, padding);
    uint8_t *desc = data + cursor + padding;
    __builtin_memset(desc, 0, TX_DESCRIPTOR);
    desc[0] = (uint8_t)wire;
    desc[1] = (uint8_t)(wire >> 8);
    desc[3] = 0xc0; /* First and last descriptor for an ordinary Ethernet frame. */
    __builtin_memcpy(desc + TX_DESCRIPTOR, frame, length);
    __builtin_memset(desc + TX_DESCRIPTOR + length, 0, wire - length);
    return cursor + padding + TX_DESCRIPTOR + wire;
}

enum rtl8152_tx_state {
    RTL8152_TX_IDLE,
    RTL8152_TX_SUBMITTING,
    RTL8152_TX_PENDING,
    RTL8152_TX_RECOVERING,
};

struct r8152 {
    struct usb_device *udev;
    struct net_device *netdev;
    struct urb *rx, *tx;
    struct delayed_work link_work, rx_retry_work, tx_timeout_work;
    /* Serialize open, close and unbind, and gate I/O from atomic callbacks. */
    struct mutex lifecycle_lock;
    spinlock_t io_lock;
    bool active, disconnected, rx_halted;
    enum rtl8152_tx_state tx_state;
    unsigned long tx_deadline;
    u16 link;
    u32 tx_len;
};

static void rtl8152_link_work(struct work_struct *work)
{
    struct r8152 *tp = container_of(to_delayed_work(work), struct r8152, link_work);
    unsigned long flags;
    u16 link;
    if (rtl8153_read_link(tp->udev, tp->link, &link))
        link = 0;
    tp->link = link;
    if (link & RTL8153_LINK_UP)
        netif_carrier_on(tp->netdev);
    else
        netif_carrier_off(tp->netdev);
    spin_lock_irqsave(&tp->io_lock, flags);
    if (tp->active && netif_running(tp->netdev))
        queue_delayed_work(system_long_wq, &tp->link_work, msecs_to_jiffies(250));
    spin_unlock_irqrestore(&tp->io_lock, flags);
}

static bool rtl8152_rx_stopped(int status)
{
    return status == -ENODEV || status == -ESHUTDOWN || status == -ENOENT ||
           status == -ECONNRESET || status == -EPERM;
}

static void rtl8152_queue_rx_retry(struct r8152 *tp, int status, bool halted)
{
    if (rtl8152_rx_stopped(status)) return;
    unsigned long flags;
    spin_lock_irqsave(&tp->io_lock, flags);
    if (tp->active && netif_running(tp->netdev)) {
        tp->rx_halted = halted;
        queue_delayed_work(system_long_wq, &tp->rx_retry_work,
                           msecs_to_jiffies(RTL8153_RX_RETRY_MS));
    }
    spin_unlock_irqrestore(&tp->io_lock, flags);
}

static void rtl8152_resubmit_rx(struct r8152 *tp, gfp_t flags)
{
    int rc = usb_submit_urb(tp->rx, flags);
    if (rc) {
        tp->netdev->stats.rx_errors++;
        rtl8152_queue_rx_retry(tp, rc, rc == -EPIPE);
    }
}

static void rtl8152_rx_retry(struct work_struct *work)
{
    struct r8152 *tp = container_of(to_delayed_work(work), struct r8152, rx_retry_work);
    unsigned long flags;
    spin_lock_irqsave(&tp->io_lock, flags);
    bool retry = tp->active && netif_running(tp->netdev);
    bool halted = tp->rx_halted;
    spin_unlock_irqrestore(&tp->io_lock, flags);
    if (!retry) return;

    if (halted) {
        int rc = usb_clear_halt(tp->udev, tp->rx->pipe);
        if (rc) {
            tp->netdev->stats.rx_errors++;
            rtl8152_queue_rx_retry(tp, rc, true);
            return;
        }
    }
    rtl8152_resubmit_rx(tp, GFP_KERNEL);
}

static void read_bulk_callback(struct urb *urb)
{
    struct net_device *dev = urb->context;
    struct r8152 *tp = netdev_priv(dev);
    u32 cursor = 0, len;
    const u8 *frame;
    int rc;
    if (!READ_ONCE(tp->active) || !netif_running(dev) || rtl8152_rx_stopped(urb->status))
        return;
    if (urb->status) {
        dev->stats.rx_errors++;
        rtl8152_queue_rx_retry(tp, urb->status, urb->status == -EPIPE);
        return;
    }
    while ((rc = rtl8153_rx_next(urb->transfer_buffer, urb->actual_length,
                                 &cursor, &frame, &len)) > 0) {
        struct sk_buff *skb = netdev_alloc_skb_ip_align(dev, len);
        if (!skb) {
            dev->stats.rx_dropped++;
            continue;
        }
        skb_put_data(skb, frame, len);
        skb->protocol = eth_type_trans(skb, dev);
        dev->stats.rx_packets++;
        dev->stats.rx_bytes += len;
        netif_rx(skb);
    }
    if (rc < 0) dev->stats.rx_errors++;
    rtl8152_resubmit_rx(tp, GFP_ATOMIC);
}

static void write_bulk_callback(struct urb *urb)
{
    struct net_device *dev = urb->context;
    struct r8152 *tp = netdev_priv(dev);
    unsigned long flags;
    spin_lock_irqsave(&tp->io_lock, flags);
    if (urb->status)
        dev->stats.tx_errors++;
    else {
        dev->stats.tx_packets++;
        dev->stats.tx_bytes += tp->tx_len;
    }
    if (tp->tx_state != RTL8152_TX_RECOVERING) {
        tp->tx_state = RTL8152_TX_IDLE;
        if (tp->active && netif_running(dev)) netif_wake_queue(dev);
    }
    spin_unlock_irqrestore(&tp->io_lock, flags);
}

static void rtl8152_tx_timeout(struct work_struct *work)
{
    struct r8152 *tp = container_of(to_delayed_work(work), struct r8152, tx_timeout_work);
    struct net_device *dev = tp->netdev;
    unsigned long flags;
    spin_lock_irqsave(&tp->io_lock, flags);
    if (!tp->active || !netif_running(dev) || tp->tx_state != RTL8152_TX_PENDING) {
        spin_unlock_irqrestore(&tp->io_lock, flags);
        return;
    }
    unsigned long now = jiffies;
    if (time_before(now, tp->tx_deadline)) {
        /* A previous transfer may have left a watchdog scheduled. */
        queue_delayed_work(system_long_wq, &tp->tx_timeout_work, tp->tx_deadline - now);
        spin_unlock_irqrestore(&tp->io_lock, flags);
        return;
    }
    tp->tx_state = RTL8152_TX_RECOVERING;
    spin_unlock_irqrestore(&tp->io_lock, flags);

    dev_warn(&dev->dev, "transmit timed out, cancelling USB request\n");
    /* Completion may run inside kill. Keep the queue stopped until it returns. */
    usb_kill_urb(tp->tx);

    spin_lock_irqsave(&tp->io_lock, flags);
    tp->tx_state = RTL8152_TX_IDLE;
    if (tp->active && netif_running(dev)) netif_wake_queue(dev);
    spin_unlock_irqrestore(&tp->io_lock, flags);
}

static netdev_tx_t rtl8152_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
    struct r8152 *tp = netdev_priv(dev);
    struct urb *urb = tp->tx;
    unsigned long flags;
    spin_lock_irqsave(&tp->io_lock, flags);
    bool ready = tp->active && netif_running(dev) && tp->tx_state == RTL8152_TX_IDLE;
    spin_unlock_irqrestore(&tp->io_lock, flags);
    if (!ready) return NETDEV_TX_BUSY;
    if (skb_linearize(skb)) goto drop;
    urb->transfer_buffer_length = rtl8153_tx_append(urb->transfer_buffer,
        TX_DESCRIPTOR + RTL8153_ETH_MAX, 0, skb->data, skb->len);
    if (!urb->transfer_buffer_length) goto drop;

    /* One outstanding URB owns the transmit buffer until completion. */
    spin_lock_irqsave(&tp->io_lock, flags);
    netif_stop_queue(dev);
    tp->tx_len = skb->len;
    tp->tx_state = RTL8152_TX_SUBMITTING;
    spin_unlock_irqrestore(&tp->io_lock, flags);

    int rc = usb_submit_urb(urb, GFP_ATOMIC);
    spin_lock_irqsave(&tp->io_lock, flags);
    if (rc) {
        tp->tx_state = RTL8152_TX_IDLE;
        if (tp->active && netif_running(dev)) netif_wake_queue(dev);
    } else if (tp->tx_state == RTL8152_TX_SUBMITTING) {
        unsigned long timeout = msecs_to_jiffies(RTL8153_TX_TIMEOUT_MS);
        tp->tx_deadline = jiffies + timeout;
        tp->tx_state = RTL8152_TX_PENDING;
        if (!delayed_work_pending(&tp->tx_timeout_work))
            queue_delayed_work(system_long_wq, &tp->tx_timeout_work, timeout);
    }
    spin_unlock_irqrestore(&tp->io_lock, flags);
    if (rc) goto drop;
    dev_kfree_skb_any(skb);
    return NETDEV_TX_OK;
drop:
    dev->stats.tx_dropped++;
    dev_kfree_skb_any(skb);
    return NETDEV_TX_OK;
}

static int rtl8152_open(struct net_device *dev)
{
    struct r8152 *tp = netdev_priv(dev);
    unsigned long flags;
    int rc = 0;
    mutex_lock(&tp->lifecycle_lock);
    if (tp->disconnected || !netif_running(dev)) {
        rc = -ENODEV;
        goto out;
    }
    if (tp->active) goto out;

    spin_lock_irqsave(&tp->io_lock, flags);
    WRITE_ONCE(tp->active, true);
    tp->link = 0;
    tp->tx_state = RTL8152_TX_IDLE;
    spin_unlock_irqrestore(&tp->io_lock, flags);
    rc = usb_submit_urb(tp->rx, GFP_KERNEL);
    spin_lock_irqsave(&tp->io_lock, flags);
    if (rc) {
        WRITE_ONCE(tp->active, false);
    } else {
        netif_start_queue(dev);
        queue_delayed_work(system_long_wq, &tp->link_work, 0);
    }
    spin_unlock_irqrestore(&tp->io_lock, flags);
out:
    mutex_unlock(&tp->lifecycle_lock);
    return rc;
}

/* Caller holds lifecycle_lock. Prevent new work before draining requests. */
static void rtl8152_stop(struct r8152 *tp)
{
    if (!tp->active) return;
    struct net_device *dev = tp->netdev;
    struct netdev_queue *txq = netdev_get_tx_queue(dev, 0);
    unsigned long flags;
    spin_lock_irqsave(&txq->_xmit_lock, flags);
    spin_lock(&tp->io_lock);
    WRITE_ONCE(tp->active, false);
    netif_stop_queue(dev);
    spin_unlock(&tp->io_lock);
    spin_unlock_irqrestore(&txq->_xmit_lock, flags);

    cancel_delayed_work_sync(&tp->tx_timeout_work);
    cancel_delayed_work_sync(&tp->rx_retry_work);
    cancel_delayed_work_sync(&tp->link_work);
    usb_kill_urb(tp->rx);
    usb_kill_urb(tp->tx);
    netif_carrier_off(dev);
}

static int rtl8152_close(struct net_device *dev)
{
    struct r8152 *tp = netdev_priv(dev);
    mutex_lock(&tp->lifecycle_lock);
    rtl8152_stop(tp);
    mutex_unlock(&tp->lifecycle_lock);
    return 0;
}

static const struct net_device_ops rtl8152_netdev_ops = {
    .ndo_open = rtl8152_open,
    .ndo_stop = rtl8152_close,
    .ndo_start_xmit = rtl8152_start_xmit,
};

static void rtl8152_free(struct net_device *dev)
{
    struct r8152 *tp = netdev_priv(dev);
    if (tp->rx) kfree(tp->rx->transfer_buffer);
    if (tp->tx) kfree(tp->tx->transfer_buffer);
    usb_free_urb(tp->rx);
    usb_free_urb(tp->tx);
    free_netdev(dev);
}

static int rtl8152_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
    struct usb_device *udev = interface_to_usbdev(intf);
    struct usb_endpoint_descriptor *in, *out;
    u8 mac[ETH_ALEN];
    u16 revision;
    (void)id;
    if (udev->speed == USB_SPEED_LOW) return -ENODEV;
    int rc = usb_find_common_endpoints(intf->cur_altsetting, &in, &out, NULL, NULL);
    if (rc) return rc;

    struct net_device *dev = alloc_etherdev(sizeof(struct r8152));
    if (!dev) return -ENOMEM;
    SET_NETDEV_DEV(dev, &intf->dev);
    struct r8152 *tp = netdev_priv(dev);
    tp->udev = udev;
    tp->netdev = dev;
    mutex_init(&tp->lifecycle_lock);
    spin_lock_init(&tp->io_lock);
    INIT_DELAYED_WORK(&tp->link_work, rtl8152_link_work);
    INIT_DELAYED_WORK(&tp->rx_retry_work, rtl8152_rx_retry);
    INIT_DELAYED_WORK(&tp->tx_timeout_work, rtl8152_tx_timeout);
    rc = -ENOMEM;
    tp->rx = usb_alloc_urb(0, GFP_KERNEL);
    tp->tx = usb_alloc_urb(0, GFP_KERNEL);
    if (!tp->rx || !tp->tx) goto fail;
    usb_fill_bulk_urb(tp->rx, udev, usb_rcvbulkpipe(udev, usb_endpoint_num(in)),
                      kmalloc(RTL8153_RX_BYTES, GFP_KERNEL), RTL8153_RX_BYTES,
                      read_bulk_callback, dev);
    usb_fill_bulk_urb(tp->tx, udev, usb_sndbulkpipe(udev, usb_endpoint_num(out)),
                      kmalloc(TX_DESCRIPTOR + RTL8153_ETH_MAX, GFP_KERNEL), 0,
                      write_bulk_callback, dev);
    tp->tx->transfer_flags |= URB_ZERO_PACKET;
    if (!tp->rx->transfer_buffer || !tp->tx->transfer_buffer) goto fail;
    rc = rtl8153_start(udev, mac, &revision);
    if (rc) goto fail;
    eth_hw_addr_set(dev, mac);
    dev->netdev_ops = &rtl8152_netdev_ops;
    netif_carrier_off(dev);
    netif_stop_queue(dev);
    rc = register_netdev(dev);
    if (rc) goto fail;
    usb_set_intfdata(intf, dev);
    return 0;
fail:
    rtl8152_free(dev);
    return rc;
}

static void rtl8152_disconnect(struct usb_interface *intf)
{
    struct net_device *dev = usb_get_intfdata(intf);
    struct r8152 *tp = netdev_priv(dev);
    usb_set_intfdata(intf, NULL);
    mutex_lock(&tp->lifecycle_lock);
    tp->disconnected = true;
    rtl8152_stop(tp);
    mutex_unlock(&tp->lifecycle_lock);
    unregister_netdev(dev);
    rtl8152_free(dev);
}

static const struct usb_device_id rtl8152_table[] = {
    { USB_DEVICE_INTERFACE_CLASS(0x0bda, 0x8153, USB_CLASS_VENDOR_SPEC) },
    { USB_DEVICE_INTERFACE_CLASS(0x0bda, 0x8053, USB_CLASS_VENDOR_SPEC) },
    { USB_DEVICE_INTERFACE_CLASS(0x2357, 0x0601, USB_CLASS_VENDOR_SPEC) },
    { }
};
MODULE_DEVICE_TABLE(usb, rtl8152_table);

static struct usb_driver rtl8152_driver = {
    .name = "r8152",
    .id_table = rtl8152_table,
    .probe = rtl8152_probe,
    .disconnect = rtl8152_disconnect,
};
module_usb_driver(rtl8152_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("Realtek RTL8153 USB Ethernet");
