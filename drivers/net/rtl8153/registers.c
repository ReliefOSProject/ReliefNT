/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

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
    uint8_t setup[8] = {type, 5, (uint8_t)address, address >> 8,
        (uint8_t)bank_and_mask, bank_and_mask >> 8, (uint8_t)length, length >> 8};
    uint32_t actual = 0;
    r->error = r->usb->operations->control(r->usb, setup, data, length, &actual);
    if (!r->error && actual != length) r->error = -EPROTO;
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
                      uint16_t mask, uint16_t expected, void (*delay_ms)(unsigned))
{
    for (unsigned attempt = 0; attempt < 100 && !r->error; ++attempt) {
        if ((read_reg(r, BANK_PLA, address, width) & mask) == expected) return;
        if (!r->error) delay_ms(2);
    }
    if (!r->error) r->error = -ETIMEDOUT;
}

static void reset_mac(struct registers *r, void (*delay_ms)(unsigned))
{
    write_reg(r, BANK_PLA, PLA_CR, 1, 0x10);
    wait_bits(r, PLA_CR, 1, 0x10, 0, delay_ms);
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

static void configure_phy(struct registers *r, uint16_t revision, void (*delay_ms)(unsigned))
{
    /* Select the PHY OCP window and bring the MII out of isolation and power-down. */
    if (revision == 0x5c00 || revision == 0x5c10 || revision == 0x5c20) {
        write_reg(r, BANK_PLA, PLA_GPHY_BASE, 2, PHY_ADC & 0xf000);
        write_reg(r, BANK_PLA, (PHY_ADC & 0xfff) | 0xb000, 2, 0x1c0);
    }
    write_reg(r, BANK_PLA, PLA_GPHY_BASE, 2, 0xa000);
    modify(r, BANK_PLA, (PHY_BMCR & 0xfff) | 0xb000, 2, 0x0c00, 0);
    wait_bits(r, (PHY_STATE & 0xfff) | 0xb000, 2, 7, 3, delay_ms);
    modify(r, BANK_PLA, (PHY_POWER & 0xfff) | 0xb000, 2, 4, 0);
}

static void negotiate(struct registers *r)
{
    write_reg(r, BANK_PLA, PLA_GPHY_BASE, 2, 0xa000);
    modify(r, BANK_PLA, (PHY_ADVERTISE & 0xfff) | 0xb000, 2, 0x1f, 0x1e1);
    modify(r, BANK_PLA, (PHY_CTRL1000 & 0xfff) | 0xb000, 2, 0x100, 0x200);
    modify(r, BANK_PLA, (PHY_BMCR & 0xfff) | 0xb000, 2, 0x0c00, 0x1200);
}

int rtl8153_start(struct usb_device *usb, void (*delay_ms)(unsigned),
                  uint8_t mac[6], uint16_t *revision)
{
    struct registers r = {.usb=usb};
    *revision = (uint16_t)(read_reg(&r, BANK_PLA, PLA_TCR1, 2) & 0x7cf0);
    if (r.error) return r.error;
    bool generation_b = *revision == 0x6000 || *revision == 0x6010;
    if (!generation_b && (*revision != 0x5c00 && *revision != 0x5c10 &&
                          *revision != 0x5c20 && *revision != 0x5c30))
        return -EOPNOTSUPP;

    wait_bits(&r, PLA_BOOT, 2, 2, 2, delay_ms);
    if (generation_b) modify(&r, BANK_USB, USB_LPM_CONFIG, 2, 1, 0);
    else {
        write_reg(&r, BANK_USB, USB_TOLERANCE, 4, 0);
        write_reg(&r, BANK_USB, USB_TOLERANCE + 4, 2, 0);
    }
    modify(&r, BANK_USB, USB_U2P3, 2, 1, 0);
    modify(&r, BANK_USB, USB_POWER_CUT, 2, generation_b ? 0x31 : 9, 0);
    if (generation_b) modify(&r, BANK_USB, USB_MISC2, 1, 1, 0);
    modify(&r, BANK_USB, USB_MISC0, 2, 1, 0);
    configure_phy(&r, *revision, delay_ms);

    modify(&r, BANK_PLA, PLA_MISC1, 2, 0, 8);
    if (generation_b) write_reg(&r, BANK_PLA, PLA_TEREDO, 1, 0xff);
    else modify(&r, BANK_PLA, PLA_TEREDO, 2, 0x80ff, 0);
    write_reg(&r, BANK_PLA, PLA_WDT6, 2, 0x10);
    write_reg(&r, BANK_PLA, PLA_REALWOW, 2, 0);
    write_reg(&r, BANK_PLA, PLA_TEREDO_TIMER, 4, 0);
    modify(&r, BANK_PLA, PLA_RCR, 4, 0xf, 0);
    reset_mac(&r, delay_ms);
    modify(&r, BANK_USB, USB_BMU_RESET, 1, 3, 0);
    modify(&r, BANK_USB, USB_BMU_RESET, 1, 0, 3);
    modify(&r, BANK_PLA, PLA_OOB, 1, 0x80, 0);
    modify(&r, BANK_PLA, PLA_SFF7, 2, 0x4000, 0);
    wait_bits(&r, PLA_OOB, 1, 2, 2, delay_ms);
    modify(&r, BANK_PLA, PLA_SFF7, 2, 0, 0x8000);
    wait_bits(&r, PLA_OOB, 1, 2, 2, delay_ms);
    modify(&r, BANK_PLA, PLA_CPCR, 2, 0x40, 0);
    write_reg(&r, BANK_PLA, PLA_RMS, 2, RTL8153_ETH_MAX + 4u);
    write_reg(&r, BANK_PLA, PLA_MTPS, 1, 192);
    modify(&r, BANK_PLA, PLA_TCR0, 2, 0, 0x80);
    reset_mac(&r, delay_ms);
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

int rtl8153_read_link(struct usb_device *usb, uint16_t previous, uint16_t *status)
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
