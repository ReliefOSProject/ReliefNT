/* SPDX-License-Identifier: BSD-4-Clause */
/*
 * The RTL8168 initialization and PHY register sequences are adapted from
 * OpenBSD re.c, rtl81x9reg.h and rgephy.c, at commit
 * 7779d12194498048b288afda664dd6271a2ec016.
 *
 * Copyright (c) 1997, 1998-2003
 *     Bill Paul <wpaul@windriver.com>.  All rights reserved.
 * Copyright (c) 1997, 1998
 *     Bill Paul <wpaul@ctr.columbia.edu>.  All rights reserved.
 * Copyright (c) 2003
 *     Bill Paul <wpaul@windriver.com>.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. All advertising materials mentioning features or use of this software
 *    must display the following acknowledgement:
 *    This product includes software developed by Bill Paul.
 * 4. Neither the name of the author nor the names of any co-contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY Bill Paul AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL Bill Paul OR THE VOICES IN HIS HEAD
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "internal.h"
#include "firmware_8168h_2.h"
#include <linux/errno.h>

/* Offsets are for the PCI Express gigabit MAC, not RTL8125. */
#define R_ID0               0x00u
#define R_ID4               0x04u
#define R_MAR0              0x08u
#define R_MAR4              0x0cu
#define R_TX_DESC_LO        0x20u
#define R_TX_DESC_HI        0x24u
#define R_COMMAND           0x37u
#define R_TX_POLL           0x38u
#define R_IMR               0x3cu
#define R_ISR               0x3eu
#define R_TX_CONFIG         0x40u
#define R_RX_CONFIG         0x44u
#define R_MISSED            0x4cu
#define R_CFG_LOCK          0x50u
#define R_CFG1              0x52u
#define R_CFG3              0x54u
#define R_CFG4              0x55u
#define R_PHYAR             0x60u
#define R_CSIDR             0x64u
#define R_CSIAR             0x68u
#define R_ERIDR             0x70u
#define R_ERIAR             0x74u
#define R_EPHYAR            0x80u
#define R_OCPDR             0xb0u
#define R_GPHY_OCP          0xb8u
#define R_DLLPR             0xd0u
#define R_MCU               0xd3u
#define R_PMCH              0x6fu
#define R_MAX_RX            0xdau
#define R_CPLUS             0xe0u
#define R_INTR_MITIGATE     0xe2u
#define R_RX_DESC_LO        0xe4u
#define R_RX_DESC_HI        0xe8u
#define R_EARLY_TX          0xecu
#define R_MISC              0xf0u
#define R_MISC_1            0xf2u

#define CMD_TX              0x04u
#define CMD_RX              0x08u
#define CMD_RESET           0x10u
#define CMD_STOP            0x80u
#define PHY_BUSY            0x80000000u
#define EPHY_FLAG           0x80000000u
#define OCP_FLAG            0x80000000u
#define ERI_FLAG            0x80000000u
#define ERI_MASK_0011       0x3u
#define ERI_MASK_1111       0xfu
#define PHY_RESET           0x8000u
#define TX_QUEUE_EMPTY      0x00000800u
#define TX_NORMAL_POLL      0x40u
#define RX_ACCEPT_MASK      0x0000000fu
#define RX_FILTER           0x0000000eu
#define RX_BASE_CONFIG      0x0000ff00u
#define TX_BASE_CONFIG      0x03000700u
#define CPLUS_BASE          0x0089u
#define HWREV_MASK          0x7c800000u
#define SPIN_BIT            0x00400000u
#define POLL_LIMIT          100u
#define PHY_OCP_BASE        0xa400u
#define PHY_PAGE_REG        0x1fu
#define RTL_DEFAULT_MTU     1500u

#define Q_PHY_PM            (1u << 0)
#define Q_CMD_STOP          (1u << 1)
#define Q_WAIT_TXQ          (1u << 2)
#define Q_WAIT_TXPOLL       (1u << 3)
#define Q_EARLY_OFF         (1u << 4)
#define Q_EARLY_OFF_V2      (1u << 5)
#define Q_RXDV_GATE         (1u << 6)
#define Q_JUMBO_V2          (1u << 7)

enum rtl8168_revision {
    REV_B1 = 1, REV_B2, REV_B3, REV_C, REV_C2, REV_CP, REV_D,
    REV_DP, REV_E, REV_E_VL, REV_F, REV_G, REV_GU, REV_H, REV_EP, REV_FP
};

/** @brief Save the first initialization or shutdown error.
 * @param d Exclusively owned device. @param error Negative errno.
 * @return The supplied errno; a prior diagnostic is not overwritten.
 */
static int rtl8168_error(struct rtl_device *d, int error)
{
    if (!d->io_error)
        d->io_error = error;
    return error;
}

static int rtl8168_wait_register(struct rtl_device *d, unsigned offset,
                                 uint32_t mask, uint32_t want)
{
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        uint32_t value = rtl_read32(d, offset);
        if (value == UINT32_MAX)
            return rtl8168_error(d, -ENODEV);
        if ((value & mask) == want)
            return 0;
        rtl_delay_us(d, 10);
    }
    return rtl8168_error(d, -ETIMEDOUT);
}

static bool rtl8168_uses_phy_ocp(const struct rtl_device *d)
{
    return d->chip_revision >= REV_G;
}

static int rtl8168_ephy_write(struct rtl_device *d, unsigned reg, uint16_t value)
{
    rtl_write32(d, R_EPHYAR, EPHY_FLAG | ((reg & 0x7fu) << 16) | value);
    int rc = rtl8168_wait_register(d, R_EPHYAR, EPHY_FLAG, 0);
    if (!rc)
        rtl_delay_us(d, 10);
    return rc;
}

static int rtl8168_ephy_read(struct rtl_device *d, unsigned reg, uint16_t *value)
{
    rtl_write32(d, R_EPHYAR, (reg & 0x7fu) << 16);
    int rc = rtl8168_wait_register(d, R_EPHYAR, EPHY_FLAG, EPHY_FLAG);
    if (!rc)
        *value = (uint16_t)rtl_read32(d, R_EPHYAR);
    return rc;
}

static int rtl8168_ephy_modify(struct rtl_device *d, unsigned reg,
                               uint16_t clear, uint16_t set)
{
    uint16_t value;
    int rc = rtl8168_ephy_read(d, reg, &value);
    if (rc)
        return rc;
    return rtl8168_ephy_write(d, reg, (value & (uint16_t)~clear) | set);
}

static uint32_t rtl8168_ocp_command(unsigned reg)
{
    /* The window addresses 16-bit words. reg << 15 is equivalent to
     * (reg / 2) << 16 for the even addresses used by RTL8168. */
    return (uint32_t)(reg >> 1) << 16;
}

static int rtl8168_mac_ocp_write(struct rtl_device *d, unsigned reg,
                                 uint16_t value)
{
    rtl_write32(d, R_OCPDR, OCP_FLAG | rtl8168_ocp_command(reg) | value);
    return 0;
}

static int rtl8168_mac_ocp_read(struct rtl_device *d, unsigned reg,
                                uint16_t *value)
{
    rtl_write32(d, R_OCPDR, rtl8168_ocp_command(reg));
    uint32_t result = rtl_read32(d, R_OCPDR);
    if (result == UINT32_MAX)
        return rtl8168_error(d, -ENODEV);
    *value = (uint16_t)result;
    return 0;
}

static int rtl8168_mac_ocp_modify(struct rtl_device *d, unsigned reg,
                                  uint16_t clear, uint16_t set)
{
    uint16_t value;
    int rc = rtl8168_mac_ocp_read(d, reg, &value);
    if (rc)
        return rc;
    return rtl8168_mac_ocp_write(d, reg, (value & (uint16_t)~clear) | set);
}

static int rtl8168_phy_ocp_write(struct rtl_device *d, unsigned reg,
                                 uint16_t value)
{
    rtl_write32(d, R_GPHY_OCP, OCP_FLAG | rtl8168_ocp_command(reg) | value);
    return rtl8168_wait_register(d, R_GPHY_OCP, OCP_FLAG, 0);
}

static int rtl8168_phy_ocp_read(struct rtl_device *d, unsigned reg,
                                uint16_t *value)
{
    rtl_write32(d, R_GPHY_OCP, rtl8168_ocp_command(reg));
    int rc = rtl8168_wait_register(d, R_GPHY_OCP, OCP_FLAG, OCP_FLAG);
    if (!rc)
        *value = (uint16_t)rtl_read32(d, R_GPHY_OCP);
    return rc;
}

static int rtl8168_phy_write_legacy(struct rtl_device *d, unsigned reg,
                                    uint16_t value)
{
    rtl_write32(d, R_PHYAR, PHY_BUSY | (reg << 16) | value);
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        if (!(rtl_read32(d, R_PHYAR) & PHY_BUSY)) {
            rtl_delay_us(d, 20);
            return 0;
        }
        rtl_delay_us(d, 25);
    }
    return rtl8168_error(d, -ETIMEDOUT);
}

static int rtl8168_phy_read_legacy(struct rtl_device *d, unsigned reg,
                                   uint16_t *value)
{
    rtl_write32(d, R_PHYAR, reg << 16);
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        uint32_t result = rtl_read32(d, R_PHYAR);
        if (result & PHY_BUSY) {
            *value = (uint16_t)result;
            rtl_delay_us(d, 20);
            return 0;
        }
        rtl_delay_us(d, 25);
    }
    return rtl8168_error(d, -ETIMEDOUT);
}

static int rtl8168_phy_write(struct rtl_device *d, unsigned reg, uint16_t value)
{
    if (rtl8168_uses_phy_ocp(d)) {
        if (reg == PHY_PAGE_REG) {
            d->phy_ocp_base = value ? (uint16_t)(value << 4) : PHY_OCP_BASE;
            return 0;
        }
        int offset = (int)reg;
        if (d->phy_ocp_base != PHY_OCP_BASE)
            offset -= 0x10;
        if (offset < 0)
            return rtl8168_error(d, -EINVAL);
        return rtl8168_phy_ocp_write(d, d->phy_ocp_base + (unsigned)offset * 2,
                                     value);
    }
    return rtl8168_phy_write_legacy(d, reg, value);
}

static int rtl8168_phy_read(struct rtl_device *d, unsigned reg, uint16_t *value)
{
    if (rtl8168_uses_phy_ocp(d)) {
        if (reg == PHY_PAGE_REG) {
            *value = d->phy_ocp_base == PHY_OCP_BASE ? 0 :
                (uint16_t)(d->phy_ocp_base >> 4);
            return 0;
        }
        int offset = (int)reg;
        if (d->phy_ocp_base != PHY_OCP_BASE)
            offset -= 0x10;
        if (offset < 0)
            return rtl8168_error(d, -EINVAL);
        return rtl8168_phy_ocp_read(d, d->phy_ocp_base + (unsigned)offset * 2,
                                    value);
    }
    return rtl8168_phy_read_legacy(d, reg, value);
}

static int rtl8168_phy_write_paged(struct rtl_device *d, uint16_t page,
                                   unsigned reg, uint16_t value)
{
    uint16_t old_page = 0;
    int rc = rtl8168_phy_read(d, PHY_PAGE_REG, &old_page);
    if (rc)
        return rc;
    rc = rtl8168_phy_write(d, PHY_PAGE_REG, page);
    if (!rc)
        rc = rtl8168_phy_write(d, reg, value);
    int restore = rtl8168_phy_write(d, PHY_PAGE_REG, old_page);
    return rc ? rc : restore;
}

static int rtl8168_phy_read_paged(struct rtl_device *d, uint16_t page,
                                  unsigned reg, uint16_t *value)
{
    uint16_t old_page = 0;
    int rc = rtl8168_phy_read(d, PHY_PAGE_REG, &old_page);
    if (rc)
        return rc;
    rc = rtl8168_phy_write(d, PHY_PAGE_REG, page);
    if (!rc)
        rc = rtl8168_phy_read(d, reg, value);
    int restore = rtl8168_phy_write(d, PHY_PAGE_REG, old_page);
    return rc ? rc : restore;
}

static int rtl8168_phy_modify_paged(struct rtl_device *d, uint16_t page,
                                    unsigned reg, uint16_t clear, uint16_t set)
{
    uint16_t value;
    int rc = rtl8168_phy_read_paged(d, page, reg, &value);
    if (rc)
        return rc;
    return rtl8168_phy_write_paged(d, page, reg,
                                   (value & (uint16_t)~clear) | set);
}

/** @brief Reset the MAC and wait for the device to acknowledge completion.
 * @param d Mapped device in task context with no spinlock held.
 * @return Zero or -ETIMEDOUT; a failed reset does not establish DMA quiescence.
 */
static int rtl8168_reset(struct rtl_device *d)
{
    rtl_write8(d, R_COMMAND, CMD_RESET);
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        rtl_delay_us(d, 100);
        if (!(rtl_read8(d, R_COMMAND) & CMD_RESET))
            return 0;
    }
    return rtl8168_error(d, -ETIMEDOUT);
}

/** @brief Apply the OpenBSD DSP workaround to the earliest RTL8169S PHYs.
 * @param d Device with a matching revision-zero or revision-one PHY.
 * @return Zero or a mailbox error; page zero restoration is attempted on error.
 */
static int rtl8168_phy_legacy_dsp(struct rtl_device *d)
{
    static const struct {
        uint8_t reg;
        bool update;
        uint16_t clear;
        uint16_t value;
    } operations[] = {
        {21, false, 0, 0x1000}, {24, false, 0, 0x65c7},
        {4, true, 0x0800, 0}, {4, true, 0xf000, 0},
        {3, false, 0, 0x00a1}, {2, false, 0, 0x0008},
        {1, false, 0, 0x1020}, {0, false, 0, 0x1000},
        {4, true, 0, 0x0800}, {4, true, 0x0800, 0},
        {4, true, 0xf000, 0x7000}, {3, false, 0, 0xff41},
        {2, false, 0, 0xde60}, {1, false, 0, 0x0140},
        {0, false, 0, 0x0077}, {4, true, 0xf000, 0xa000},
        {3, false, 0, 0xdf01}, {2, false, 0, 0xdf20},
        {1, false, 0, 0xff95}, {0, false, 0, 0xfa00},
        {4, true, 0xf000, 0xb000}, {3, false, 0, 0xff41},
        {2, false, 0, 0xde20}, {1, false, 0, 0x0140},
        {0, false, 0, 0x00bb}, {4, true, 0xf000, 0xf000},
        {3, false, 0, 0xdf01}, {2, false, 0, 0xdf20},
        {1, false, 0, 0xff95}, {0, false, 0, 0xbf00},
        {4, true, 0, 0x0800}, {4, true, 0x0800, 0}
    };
    int rc = rtl8168_phy_write(d, 31, 1);
    if (!rc) {
        for (unsigned i = 0; i < sizeof(operations) / sizeof(operations[0]); ++i) {
            uint16_t value = operations[i].value;
            if (operations[i].update) {
                rc = rtl8168_phy_read(d, operations[i].reg, &value);
                if (rc)
                    break;
                value = (value & (uint16_t)~operations[i].clear) |
                        operations[i].value;
            }
            rc = rtl8168_phy_write(d, operations[i].reg, value);
            if (rc)
                break;
        }
    }
    int restore = rtl8168_phy_write(d, 31, 0);
    if (!rc)
        rc = restore;
    if (!rc)
        rtl_delay_us(d, 40);
    return rc;
}

enum rtl8168_firmware_opcode {
    RTL_FW_PHY_READ = 0x0,
    RTL_FW_DATA_OR = 0x1,
    RTL_FW_DATA_AND = 0x2,
    RTL_FW_BACK_JUMP = 0x3,
    RTL_FW_MDIO_CHANGE = 0x4,
    RTL_FW_CLEAR_READCOUNT = 0x7,
    RTL_FW_PHY_WRITE = 0x8,
    RTL_FW_READCOUNT_SKIP = 0x9,
    RTL_FW_COMPARE_SKIP = 0xa,
    RTL_FW_COMPARE_NE_SKIP = 0xb,
    RTL_FW_WRITE_PREVIOUS = 0xc,
    RTL_FW_SKIP = 0xd,
    RTL_FW_DELAY_MS = 0xe,
};

static uint32_t rtl8168_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static int rtl8168_apply_h_firmware(struct rtl_device *d)
{
    const uint8_t *fw = rtl8168h_2_firmware;
    const unsigned size = rtl8168h_2_firmware_size;
    if (size < 45)
        return rtl8168_error(d, -EINVAL);
    unsigned checksum = 0;
    for (unsigned i = 0; i < size; ++i)
        checksum = (checksum + fw[i]) & 0xffu;
    if (checksum || rtl8168_le32(fw + 36) > size)
        return rtl8168_error(d, -EINVAL);
    unsigned start = rtl8168_le32(fw + 36);
    unsigned count = rtl8168_le32(fw + 40);
    if (count > (size - start) / 4u)
        return rtl8168_error(d, -EINVAL);

    uint32_t previous = 0;
    unsigned read_count = 0;
    bool mac_mcu = false;
    d->mac_ocp_base = 0;
    for (unsigned index = 0; index < count; ++index) {
        uint32_t action = rtl8168_le32(fw + start + index * 4u);
        unsigned opcode = action >> 28;
        unsigned reg = (action >> 16) & 0x0fffu;
        uint16_t data = (uint16_t)action;
        int rc = 0;

        switch (opcode) {
        case RTL_FW_PHY_READ: {
            uint16_t read_value = 0;
            rc = mac_mcu ? rtl8168_mac_ocp_read(d, d->mac_ocp_base + reg,
                                                &read_value) :
                rtl8168_phy_read(d, reg, &read_value);
            previous = read_value;
            ++read_count;
            break;
        }
        case RTL_FW_DATA_OR:
            previous |= data;
            break;
        case RTL_FW_DATA_AND:
            previous &= data;
            break;
        case RTL_FW_BACK_JUMP:
            if (reg + 1u > index)
                return rtl8168_error(d, -EINVAL);
            index -= reg + 1u;
            break;
        case RTL_FW_MDIO_CHANGE:
            if (data > 1)
                return rtl8168_error(d, -EINVAL);
            mac_mcu = data != 0;
            break;
        case RTL_FW_CLEAR_READCOUNT:
            read_count = 0;
            break;
        case RTL_FW_PHY_WRITE:
            if (mac_mcu) {
                if (reg == PHY_PAGE_REG)
                    d->mac_ocp_base = data << 4;
                else
                    rc = rtl8168_mac_ocp_write(d, d->mac_ocp_base + reg, data);
            } else {
                rc = rtl8168_phy_write(d, reg, data);
            }
            break;
        case RTL_FW_READCOUNT_SKIP:
            if (read_count == data)
                ++index;
            break;
        case RTL_FW_COMPARE_SKIP:
            if (previous == data)
                index += reg;
            break;
        case RTL_FW_COMPARE_NE_SKIP:
            if (previous != data)
                index += reg;
            break;
        case RTL_FW_WRITE_PREVIOUS:
            if (mac_mcu)
                rc = rtl8168_mac_ocp_write(d, d->mac_ocp_base + reg,
                                           (uint16_t)previous);
            else
                rc = rtl8168_phy_write(d, reg, (uint16_t)previous);
            break;
        case RTL_FW_SKIP:
            index += reg;
            break;
        case RTL_FW_DELAY_MS:
            rtl_delay_us(d, (unsigned)data * 1000u);
            break;
        default:
            return rtl8168_error(d, -EINVAL);
        }
        if (rc)
            return rc;
        if (index >= count)
            return rtl8168_error(d, -EINVAL);
    }
    /* Linux restores the standard Clause 22 OCP window after firmware. */
    d->phy_ocp_base = PHY_OCP_BASE;
    return 0;
}

static int rtl8168_eri_write(struct rtl_device *d, unsigned address,
                             unsigned mask, uint32_t value)
{
    if ((address & 3u) || !(mask & 0xfu))
        return rtl8168_error(d, -EINVAL);
    rtl_write32(d, R_ERIDR, value);
    rtl_write32(d, R_ERIAR, ERI_FLAG | ((mask & 0xfu) << 12) | address);
    return rtl8168_wait_register(d, R_ERIAR, ERI_FLAG, 0);
}

static int rtl8168_eri_read(struct rtl_device *d, unsigned address,
                            unsigned mask, uint32_t *value)
{
    if ((address & 3u) || !(mask & 0xfu))
        return rtl8168_error(d, -EINVAL);
    rtl_write32(d, R_ERIAR, ((mask & 0xfu) << 12) | address);
    int rc = rtl8168_wait_register(d, R_ERIAR, ERI_FLAG, ERI_FLAG);
    if (!rc)
        *value = rtl_read32(d, R_ERIDR);
    return rc;
}

static int rtl8168_eri_modify(struct rtl_device *d, unsigned address,
                              unsigned mask, uint32_t clear, uint32_t set)
{
    uint32_t value;
    int rc = rtl8168_eri_read(d, address, ERI_MASK_1111, &value);
    if (rc)
        return rc;
    return rtl8168_eri_write(d, address, mask, (value & ~clear) | set);
}

static int rtl8168_csi_write(struct rtl_device *d, unsigned address,
                             uint32_t value)
{
    rtl_write32(d, R_CSIDR, value);
    rtl_write32(d, R_CSIAR, 0x80000000u | 0xf000u |
                ((uint32_t)d->pci.function << 16) | (address & 0xfffu));
    return rtl8168_wait_register(d, R_CSIAR, 0x80000000u, 0);
}

static int rtl8168_csi_read(struct rtl_device *d, unsigned address,
                            uint32_t *value)
{
    rtl_write32(d, R_CSIAR, 0xf000u | ((uint32_t)d->pci.function << 16) |
                (address & 0xfffu));
    int rc = rtl8168_wait_register(d, R_CSIAR, 0x80000000u,
                                   0x80000000u);
    if (!rc)
        *value = rtl_read32(d, R_CSIDR);
    return rc;
}

static int rtl8168_csi_modify(struct rtl_device *d, unsigned address,
                              uint32_t clear, uint32_t set)
{
    uint32_t value;
    int rc = rtl8168_csi_read(d, address, &value);
    if (rc)
        return rc;
    return rtl8168_csi_write(d, address, (value & ~clear) | set);
}

static int rtl8168_set_def_aspm_entry_latency(struct rtl_device *d)
{
    /* Linux falls back to CSI when standard PCI extended config is absent. */
    return rtl8168_csi_modify(d, 0x70c, 0xff000000u, 0x27000000u);
}

int rtl8168_read_mac(struct rtl_device *d)
{
    uint32_t low, high;
    int rc;

    /* Linux uses ERI 0xe0/0xe4 for RTL8168EVL and later, except EVL. */
    if (d->chip_revision >= REV_F) {
        rc = rtl8168_eri_read(d, 0xe0, ERI_MASK_1111, &low);
        if (rc)
            return rc;
        rc = rtl8168_eri_read(d, 0xe4, ERI_MASK_1111, &high);
        if (rc)
            return rc;
        d->mac[0] = low;
        d->mac[1] = low >> 8;
        d->mac[2] = low >> 16;
        d->mac[3] = low >> 24;
        d->mac[4] = high;
        d->mac[5] = high >> 8;
        return 0;
    }

    low = rtl_read32(d, R_ID0);
    high = rtl_read32(d, R_ID4);
    d->mac[0] = low;
    d->mac[1] = low >> 8;
    d->mac[2] = low >> 16;
    d->mac[3] = low >> 24;
    d->mac[4] = high;
    d->mac[5] = high >> 8;
    return 0;
}

static int rtl8168_h_phy_param(struct rtl_device *d, uint16_t parameter,
                               uint16_t clear, uint16_t set)
{
    int rc = rtl8168_phy_write_paged(d, 0x0a43, 0x13, parameter);
    if (rc)
        return rc;
    return rtl8168_phy_modify_paged(d, 0x0a43, 0x14, clear, set);
}

static int rtl8168_h_phy_config(struct rtl_device *d)
{
    int rc = rtl8168_apply_h_firmware(d);
    if (rc)
        return rc;
    rc = rtl8168_h_phy_param(d, 0x808a, 0x003f, 0x000a);
    if (rc)
        return rc;
    rc = rtl8168_h_phy_param(d, 0x0811, 0, 0x0800);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0a42, 0x16, 0, 0x0002);
    if (rc)
        return rc;
    /* rtl8168g_enable_gphy_10m() */
    rc = rtl8168_phy_modify_paged(d, 0x0a44, 0x11, 0, 0x0800);
    if (rc)
        return rc;

    /* The ADC bias value is sampled from the MAC OCP window. */
    rc = rtl8168_mac_ocp_write(d, 0xdd02, 0x807d);
    if (rc)
        return rc;
    uint16_t data1, data2;
    rc = rtl8168_mac_ocp_read(d, 0xdd02, &data1);
    if (rc)
        return rc;
    rc = rtl8168_mac_ocp_read(d, 0xdd00, &data2);
    if (rc)
        return rc;
    uint16_t ioffset = (uint16_t)(((data2 >> 1) & 0x7ff8u) | (data2 & 7u));
    if (data1 & 0x80u)
        ioffset |= 0x8000u;
    if (ioffset != 0xffffu) {
        rc = rtl8168_phy_write_paged(d, 0x0bcf, 0x16, ioffset);
        if (rc)
            return rc;
    }

    uint16_t value;
    rc = rtl8168_phy_read_paged(d, 0x0bcd, 0x16, &value);
    if (rc)
        return rc;
    uint16_t rlen = (value & 0xfu) > 3u ? (uint16_t)((value & 0xfu) - 3u) : 0;
    value = (uint16_t)(rlen | (rlen << 4) | (rlen << 8) | (rlen << 12));
    rc = rtl8168_phy_write_paged(d, 0x0bcd, 0x17, value);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0a44, 0x11, 0x0080, 0);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0a43, 0x10, 0x0001, 0);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0a43, 0x10, 0x0004, 0);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0a4c, 0x15, 0, 0x0040);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0bf8, 0x12, 0xe000, 0xa000);
    if (rc)
        return rc;
    /* rtl8125_legacy_force_mode() */
    rc = rtl8168_phy_modify_paged(d, 0x0a5b, 0x12, 0x8000, 0);
    if (rc)
        return rc;
    /* rtl8168g_config_eee_phy() followed by rtl8125_common_config_eee_phy(). */
    rc = rtl8168_phy_modify_paged(d, 0x0a43, 0x11, 0, 0x0010);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0a6d, 0x14, 0x0010, 0);
    if (rc)
        return rc;
    rc = rtl8168_phy_modify_paged(d, 0x0a42, 0x14, 0x0080, 0);
    if (rc)
        return rc;
    return rtl8168_phy_modify_paged(d, 0x0a4a, 0x11, 0x0200, 0);
}

static int rtl8168_h_mac_config(struct rtl_device *d)
{
    static const struct {
        uint8_t reg;
        uint16_t clear;
        uint16_t set;
    } ephy[] = {
        {0x1e, 0x0800, 0x0001}, {0x1d, 0x0000, 0x0800},
        {0x05, 0xffff, 0x2089}, {0x06, 0xffff, 0x5881},
        {0x04, 0xffff, 0x854a}, {0x01, 0xffff, 0x068b},
    };
    for (unsigned i = 0; i < sizeof(ephy) / sizeof(ephy[0]); ++i) {
        int rc = rtl8168_ephy_modify(d, ephy[i].reg, ephy[i].clear, ephy[i].set);
        if (rc)
            return rc;
    }

    /* FIFO and packet-filter settings from rtl_hw_start_8168h_1(). */
    int rc = rtl8168_eri_write(d, 0xc8, ERI_MASK_1111, (0x08u << 16) | 0x02u);
    if (rc)
        return rc;
    rc = rtl8168_eri_write(d, 0xe8, ERI_MASK_1111, (0x10u << 16) | 0x06u);
    if (rc)
        return rc;
    rc = rtl8168_eri_write(d, 0xcc, 1, 0x38);
    if (rc)
        return rc;
    rc = rtl8168_eri_write(d, 0xd0, 1, 0x48);
    if (rc)
        return rc;
    rc = rtl8168_set_def_aspm_entry_latency(d);
    if (rc)
        return rc;
    rc = rtl8168_eri_modify(d, 0xdc, ERI_MASK_1111, 1, 0);
    if (rc)
        return rc;
    rc = rtl8168_eri_modify(d, 0xdc, ERI_MASK_1111, 0, 1);
    if (rc)
        return rc;
    rc = rtl8168_eri_write(d, 0x5f0, ERI_MASK_0011, 0x4f87);
    if (rc)
        return rc;
    rtl_write32(d, R_MISC, rtl_read32(d, R_MISC) & ~0x00080000u);
    rc = rtl8168_eri_modify(d, 0xdc, ERI_MASK_1111, 0, 0x001c);
    if (rc)
        return rc;
    rc = rtl8168_eri_write(d, 0xc0, ERI_MASK_0011, 0);
    if (rc)
        return rc;
    rc = rtl8168_eri_write(d, 0xb8, ERI_MASK_0011, 0);
    if (rc)
        return rc;
    rc = rtl8168_eri_modify(d, 0x2fc, ERI_MASK_1111, 0x06, 0x01);
    if (rc)
        return rc;
    rc = rtl8168_eri_modify(d, 0x1b0, ERI_MASK_1111, 0x1000, 0);
    if (rc)
        return rc;

    rtl_write8(d, R_DLLPR, rtl_read8(d, R_DLLPR) & (uint8_t)~0x40u);
    rtl_write8(d, R_MISC_1, rtl_read8(d, R_MISC_1) & (uint8_t)~0x40u);
    rtl_write8(d, R_DLLPR, rtl_read8(d, R_DLLPR) & (uint8_t)~0x80u);
    rtl_write8(d, R_CFG3, rtl_read8(d, R_CFG3) & (uint8_t)~0x02u);

    uint16_t saw_count;
    rc = rtl8168_phy_read_paged(d, 0x0c42, 0x13, &saw_count);
    if (rc)
        return rc;
    saw_count &= 0x3fffu;
    if (saw_count) {
        uint16_t timer = (uint16_t)((16000000u / saw_count) & 0x0fffu);
        rc = rtl8168_mac_ocp_modify(d, 0xd412, 0x0fffu, timer);
        if (rc)
            return rc;
    }
    rc = rtl8168_mac_ocp_modify(d, 0xe056, 0x00f0, 0);
    if (rc)
        return rc;
    rc = rtl8168_mac_ocp_modify(d, 0xe052, 0x6000, 0x8008);
    if (rc)
        return rc;
    rc = rtl8168_mac_ocp_modify(d, 0xe0d6, 0x01ff, 0x017f);
    if (rc)
        return rc;
    rc = rtl8168_mac_ocp_modify(d, 0xd420, 0x0fffu, 0x047f);
    if (rc)
        return rc;
    rtl8168_mac_ocp_write(d, 0xe63e, 1);
    rtl8168_mac_ocp_write(d, 0xe63e, 0);
    rtl8168_mac_ocp_write(d, 0xc094, 0);
    rc = rtl8168_mac_ocp_write(d, 0xc09e, 0);
    if (rc)
        return rc;
    return rtl8168_mac_ocp_modify(d, 0xc0ac, 0, 0x1f80);
}

/** @brief Wake and reset the copper PHY, then advertise standard link modes.
 * @param d Identified mapped device; task context, no spinlock held.
 * @return Zero, -EIO, or -ETIMEDOUT. Link negotiation continues asynchronously.
 */
static int rtl8168_setup_phy(struct rtl_device *d)
{
    uint16_t bmcr = 0, id1, id2;
    int rc;

    if (rtl8168_uses_phy_ocp(d) && !d->phy_ocp_base)
        d->phy_ocp_base = PHY_OCP_BASE;
    if (d->quirks & Q_PHY_PM)
        rtl_write8(d, R_PMCH, rtl_read8(d, R_PMCH) | 0x80u);
    rc = rtl8168_phy_write(d, 0x1f, 0);
    if (rc)
        return rc;
    rc = rtl8168_phy_write(d, 0x0e, 0);
    if (rc)
        return rc;
    rc = rtl8168_phy_write(d, 0x00, PHY_RESET);
    if (rc)
        return rc;
    for (unsigned i = 0; i < POLL_LIMIT; ++i) {
        rtl_delay_us(d, 1000);
        rc = rtl8168_phy_read(d, 0x00, &bmcr);
        if (rc)
            return rc;
        if (bmcr == 0xffffu)
            return rtl8168_error(d, -EIO);
        if (!(bmcr & PHY_RESET))
            break;
    }
    if (bmcr & PHY_RESET)
        return rtl8168_error(d, -ETIMEDOUT);

    rc = rtl8168_phy_read(d, 2, &id1);
    if (rc)
        return rc;
    rc = rtl8168_phy_read(d, 3, &id2);
    if (rc)
        return rc;
    if ((!id1 && !id2) || (id1 == 0xffffu && id2 == 0xffffu))
        return rtl8168_error(d, -EIO);
    if (((id1 == 0x001cu && (id2 & 0xfff0u) == 0xc910u) ||
         (id1 == 0x0381u && (id2 & 0xfff0u) == 0x3110u)) &&
        (id2 & 0x000fu) <= 1u) {
        rc = rtl8168_phy_legacy_dsp(d);
        if (rc)
            return rc;
    }

    /* CSMA and 10/100 half/full; advertise both 1000BASE-T duplex modes. */
    rc = rtl8168_phy_write(d, 0x04, 0x01e1u);
    if (rc)
        return rc;
    rc = rtl8168_phy_write(d, 0x09, 0x0300u);
    if (rc)
        return rc;
    rc = rtl8168_phy_write(d, 0x00, 0x1200u);
    if (rc)
        return rc;
    if (d->chip_revision == REV_H)
        rc = rtl8168_h_phy_config(d);
    return rc;
}

/** @brief Identify only PCI 10ec:8168 and a known OpenBSD MAC revision family.
 * @param d Mapped PCI function with the original, pre-reset TxConfig snapshot.
 * @return Zero with revision, name and quirks, or -ENODEV with no chip name.
 */
int rtl8168_identify(struct rtl_device *d)
{
    enum rtl8168_revision rev;
    const char *name;
    uint32_t flags = 0;

    d->chip_name = 0;
    d->chip_revision = 0;
    d->quirks = 0;
    if (d->pci.vendor_id != 0x10ecu || d->pci.device_id != 0x8168u)
        return -ENODEV;

    switch (d->xid & HWREV_MASK) {
    case 0x30000000u: rev = REV_B1; name = "RTL8111B/8168B"; break;
    case 0x38000000u:
        rev = (d->xid & SPIN_BIT) ? REV_B3 : REV_B2;
        name = "RTL8111B/8168B"; break;
    case 0x3c000000u:
        rev = (d->xid & SPIN_BIT) ? REV_C2 : REV_C;
        name = "RTL8111C/8168C"; break;
    case 0x3c800000u: rev = REV_CP; name = "RTL8111CP/8168CP"; break;
    case 0x28000000u: rev = REV_D; name = "RTL8111D/8168D"; break;
    case 0x28800000u: rev = REV_DP; name = "RTL8111DP/8168DP"; break;
    case 0x2c000000u: rev = REV_E; name = "RTL8111E/8168E"; break;
    case 0x2c800000u: rev = REV_E_VL; name = "RTL8111E-VL/8168E-VL"; break;
    case 0x48000000u: rev = REV_F; name = "RTL8111F/8168F"; break;
    case 0x4c000000u: rev = REV_G; name = "RTL8111G/8168G"; break;
    case 0x50800000u: rev = REV_GU; name = "RTL8111GU/8168GU"; break;
    case 0x54000000u: rev = REV_H; name = "RTL8111H/8168H"; break;
    case 0x50000000u: rev = REV_EP; name = "RTL8111EP/8168EP"; break;
    case 0x54800000u: rev = REV_FP; name = "RTL8111FP/8168FP"; break;
    default: return -ENODEV;
    }

    switch (rev) {
    case REV_B1: case REV_B2: case REV_B3:
        break;
    case REV_DP:
        flags = Q_JUMBO_V2 | Q_WAIT_TXPOLL;
        break;
    case REV_D: case REV_E:
        flags = Q_JUMBO_V2 | Q_CMD_STOP | Q_PHY_PM;
        break;
    case REV_E_VL: case REV_F:
        flags = Q_JUMBO_V2 | Q_CMD_STOP | Q_WAIT_TXQ | Q_EARLY_OFF;
        break;
    case REV_G: case REV_GU: case REV_H: case REV_EP: case REV_FP:
        flags = Q_JUMBO_V2 | Q_CMD_STOP | Q_WAIT_TXQ |
                Q_EARLY_OFF_V2 | Q_RXDV_GATE;
        break;
    default:
        flags = Q_JUMBO_V2 | Q_CMD_STOP;
        break;
    }
    d->chip_revision = (unsigned)rev;
    d->quirks = flags;
    d->chip_name = name;
    return 0;
}

/** @brief Reset and configure the classic gigabit rings, filters and copper PHY.
 * @param d Identified device with initialized DMA and bus mastering enabled.
 * @return Zero after RX/TX enable, or negative errno with DMA retained for stop.
 */
int rtl8168_start(struct rtl_device *d)
{
    uint32_t mac_lo, mac_hi, rxcfg;
    int rc;

    rtl_write16(d, R_IMR, 0);
    rtl_write16(d, R_ISR, 0xffffu);
    rc = rtl8168_reset(d);
    if (rc)
        return rc;

    d->phy_ocp_base = PHY_OCP_BASE;
    d->mac_ocp_base = 0;

    /* C+ mode must be the first configuration after reset. */
    rtl_write16(d, R_CPLUS, CPLUS_BASE);
    rtl_write16(d, R_IMR, 0);
    rtl_write16(d, R_ISR, 0xffffu);

    mac_lo = (uint32_t)d->mac[0] | ((uint32_t)d->mac[1] << 8) |
             ((uint32_t)d->mac[2] << 16) | ((uint32_t)d->mac[3] << 24);
    mac_hi = (uint32_t)d->mac[4] | ((uint32_t)d->mac[5] << 8);
    rtl_write8(d, R_CFG_LOCK, 0xc0u);
    rtl_write32(d, R_ID4, mac_hi);
    rtl_write32(d, R_ID0, mac_lo);
    if (d->quirks & Q_JUMBO_V2) {
        rtl_write8(d, R_CFG3, rtl_read8(d, R_CFG3) | 0x04u);
        if (d->chip_revision != REV_DP) {
            uint8_t jumbo_bit = d->chip_revision == REV_E ? 0x01u : 0x02u;
            rtl_write8(d, R_CFG4, rtl_read8(d, R_CFG4) | jumbo_bit);
        }
    }
    rc = rtl8168_setup_phy(d);
    if (rc)
        return rc;

    if (d->chip_revision == REV_H) {
        rc = rtl8168_mac_ocp_write(d, 0xe048, RTL_DEFAULT_MTU + 14u + 0x20u);
        if (rc)
            return rc;
        rc = rtl8168_h_mac_config(d);
        if (rc)
            return rc;
    }

    rtl_write32(d, R_RX_DESC_HI, (uint32_t)(d->rx_physical >> 32));
    rtl_write32(d, R_RX_DESC_LO, (uint32_t)d->rx_physical);
    rtl_write32(d, R_TX_DESC_HI, (uint32_t)(d->tx_physical >> 32));
    rtl_write32(d, R_TX_DESC_LO, (uint32_t)d->tx_physical);
    uint32_t tx_config = TX_BASE_CONFIG;
    if (d->chip_revision >= REV_E_VL)
        tx_config |= 1u << 7; /* TXCFG_AUTO_FIFO */
    rtl_write32(d, R_TX_CONFIG, tx_config);
    rtl_write8(d, R_EARLY_TX, d->chip_revision >= REV_E_VL ? 0x27u : 0x3fu);
    rxcfg = RX_BASE_CONFIG | RX_FILTER;
    if (d->quirks & Q_EARLY_OFF)
        rxcfg |= 0x00003800u;
    else if (d->quirks & Q_EARLY_OFF_V2)
        rxcfg |= 0x00000800u;
    rtl_write32(d, R_MAR0, 0xffffffffu);
    rtl_write32(d, R_MAR4, 0xffffffffu);
    rtl_write32(d, R_RX_CONFIG, rxcfg);
    rtl_write32(d, R_MISSED, 0);
    rtl_write16(d, R_MAX_RX, RTL_BUFFER_SIZE);
    rtl_write8(d, R_CFG1, rtl_read8(d, R_CFG1) | 0x20u);
    rtl_write16(d, R_INTR_MITIGATE, 0);
    rtl_write8(d, R_CFG_LOCK, 0);

    /* Descriptor contents and both halves of their addresses precede DMA. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    rtl_write8(d, R_COMMAND, CMD_TX | CMD_RX);
    return 0;
}

/** @brief Stop RX admission, drain the revision-specific TX path and reset DMA.
 * @param d Identified mapped device, including partially initialized devices.
 * @return Zero only after successful drain and reset; otherwise retain DMA memory.
 */
int rtl8168_stop(struct rtl_device *d)
{
    uint8_t command;
    int rc = 0;

    rtl_write16(d, R_IMR, 0);
    rtl_write16(d, R_ISR, 0xffffu);
    rtl_write32(d, R_RX_CONFIG, rtl_read32(d, R_RX_CONFIG) & ~RX_ACCEPT_MASK);
    command = rtl_read8(d, R_COMMAND);
    if (command & (CMD_TX | CMD_RX)) {
        if (d->quirks & Q_WAIT_TXPOLL) {
            unsigned i;
            for (i = 0; i < POLL_LIMIT; ++i) {
                if (!(rtl_read8(d, R_TX_POLL) & TX_NORMAL_POLL))
                    break;
                rtl_delay_us(d, 20);
            }
            if (i == POLL_LIMIT)
                rc = rtl8168_error(d, -ETIMEDOUT);
            rtl_write8(d, R_COMMAND, 0);
        } else if (d->quirks & Q_CMD_STOP) {
            rtl_write8(d, R_COMMAND, CMD_STOP | CMD_TX | CMD_RX);
            if (d->quirks & Q_WAIT_TXQ) {
                unsigned i;
                for (i = 0; i < POLL_LIMIT; ++i) {
                    if (rtl_read32(d, R_TX_CONFIG) & TX_QUEUE_EMPTY)
                        break;
                    rtl_delay_us(d, 100);
                }
                if (i == POLL_LIMIT)
                    rc = rtl8168_error(d, -ETIMEDOUT);
            }
        } else {
            rtl_write8(d, R_COMMAND, 0);
        }
        rtl_delay_us(d, 1000);
    }
    if (rtl8168_reset(d) && !rc)
        rc = -ETIMEDOUT;
    rtl_write16(d, R_IMR, 0);
    rtl_write16(d, R_ISR, 0xffffu);
    return rc;
}
