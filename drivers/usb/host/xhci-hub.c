/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"
#include <linux/slab.h>

#define PORT_CONNECT BIT(0)
#define PORT_PE BIT(1)
#define PORT_OC BIT(3)
#define PORT_RESET BIT(4)
#define PORT_PLS_MASK (15u << 5)
#define PORT_POWER BIT(9)
#define PORT_LINK_STROBE BIT(16)
#define PORT_CSC BIT(17)
#define PORT_PEC BIT(18)
#define PORT_WRC BIT(19)
#define PORT_OCC BIT(20)
#define PORT_RC BIT(21)
#define PORT_PLC BIT(22)
#define PORT_CEC BIT(23)
#define PORT_WR BIT(31)
#define PORT_RWC_BITS (PORT_CSC | PORT_PEC | PORT_WRC | PORT_OCC | PORT_RC | PORT_PLC | PORT_CEC)

void xhci_free_port_arrays(struct xhci_hcd *xhci)
{
    kfree(xhci->usb3_rhub.ports);
    kfree(xhci->usb2_rhub.ports);
    kfree(xhci->hw_ports);
    xhci->usb3_rhub = (struct xhci_hub){0};
    xhci->usb2_rhub = (struct xhci_hub){0};
    xhci->hw_ports = NULL;
}

/** @brief Number ports within each protocol while preserving hardware slot routing. */
int xhci_setup_port_arrays(struct xhci_hcd *xhci)
{
    struct xhci_hub *usb2 = &xhci->usb2_rhub, *usb3 = &xhci->usb3_rhub;
    xhci->hw_ports = kcalloc(xhci->max_ports, sizeof(*xhci->hw_ports), GFP_KERNEL);
    if (!xhci->hw_ports) return -ENOMEM;
    for (unsigned int i = 0; i < xhci->max_ports; ++i) {
        struct xhci_port_cap *cap = &xhci->port_caps[i];
        struct xhci_hub *rhub = cap->major == 2 ? usb2 : cap->major == 3 ? usb3 : NULL;
        if (!rhub) continue;
        struct xhci_port *port = &xhci->hw_ports[i];
        port->addr = (__le32 __iomem *)(xhci->mapping + xhci->operational + 0x400 + 16 * i);
        port->port_cap = cap;
        port->hw_portnum = i;
        port->hcd_portnum = rhub->num_ports++;
        port->rhub = rhub;
        rhub->maj_rev = cap->major;
        if (cap->minor > rhub->min_rev) rhub->min_rev = cap->minor;
    }
    if (!(usb2->num_ports + usb3->num_ports) || usb2->num_ports > USB_MAXCHILDREN ||
        usb3->num_ports > USB_SS_MAXPORTS) {
        xhci_free_port_arrays(xhci);
        return -EINVAL;
    }
    if (usb2->num_ports) usb2->ports = kcalloc(usb2->num_ports, sizeof(*usb2->ports), GFP_KERNEL);
    if (usb3->num_ports) usb3->ports = kcalloc(usb3->num_ports, sizeof(*usb3->ports), GFP_KERNEL);
    if ((usb2->num_ports && !usb2->ports) || (usb3->num_ports && !usb3->ports)) {
        xhci_free_port_arrays(xhci);
        return -ENOMEM;
    }
    for (unsigned int i = 0; i < xhci->max_ports; ++i) {
        struct xhci_port *port = &xhci->hw_ports[i];
        if (port->rhub) port->rhub->ports[port->hcd_portnum] = port;
    }
    return 0;
}

static int xhci_hub_descriptor(struct xhci_hcd *xhci, struct xhci_hub *rhub,
                               u16 value, char *buf, u16 length)
{
    bool ss = rhub->maj_rev == 3;
    unsigned int bytes = 1 + rhub->num_ports / 8;
    struct usb_hub_descriptor desc = {
        .bDescLength = ss ? USB_DT_SS_HUB_SIZE : USB_DT_HUB_NONVAR_SIZE + bytes * 2,
        .bDescriptorType = ss ? USB_DT_SS_HUB : USB_DT_HUB,
        .bNbrPorts = rhub->num_ports, .bPwrOn2PwrGood = 10,
        .wHubCharacteristics = cpu_to_le16(HUB_CHAR_INDV_PORT_OCPM |
                               (xhci->per_port_power ? HUB_CHAR_INDV_PORT_LPSM : HUB_CHAR_NO_LPSM)),
    };
    if (value >> 8 != desc.bDescriptorType) return -EPIPE;
    if (!ss) memset((u8 *)&desc.u + bytes, 0xff, bytes);
    for (unsigned int i = 0; i < rhub->num_ports; ++i) {
        if (!(readl(rhub->ports[i]->addr) & BIT(30))) continue;
        if (ss) desc.u.ss.DeviceRemovable |= cpu_to_le16(BIT(i + 1));
        else desc.u.hs.DeviceRemovable[(i + 1) / 8] |= BIT((i + 1) % 8);
    }
    memcpy(buf, &desc, length < desc.bDescLength ? length : desc.bDescLength);
    return 0;
}

/* Changes are sticky until a matching ClearPortFeature. Reading either the
 * interrupt bitmap or the status word must not acknowledge any other bit. */
static int xhci_port_status(struct xhci_port *port, u32 reg, u16 value, char *buf, u16 len)
{
    bool ss = port->rhub->maj_rev == 3;
    u16 status = reg & USB_SS_PORT_STAT_MASK, change = 0;
    u8 id = (reg >> 10) & 15;
    if (len < 4) return -EPIPE;
    if (reg & PORT_POWER) status |= ss ? USB_SS_PORT_STAT_POWER : USB_PORT_STAT_POWER;
    if (reg & PORT_CSC) change |= USB_PORT_STAT_C_CONNECTION;
    if (reg & PORT_OCC) change |= USB_PORT_STAT_C_OVERCURRENT;
    if (reg & PORT_RC) change |= USB_PORT_STAT_C_RESET;
    if (ss) {
        status |= reg & PORT_PLS_MASK;
        if (reg & PORT_WRC) change |= USB_PORT_STAT_C_BH_RESET;
        if (reg & PORT_PLC) change |= USB_PORT_STAT_C_LINK_STATE;
        if (reg & PORT_CEC) change |= USB_PORT_STAT_C_CONFIG_ERROR;
    } else {
        if (reg & PORT_PEC) change |= USB_PORT_STAT_C_ENABLE;
        if (reg & PORT_PLC) change |= USB_PORT_STAT_C_SUSPEND;
        if ((reg & PORT_PLS_MASK) == USB_SS_PORT_LS_U3) status |= USB_PORT_STAT_SUSPEND;
        if (reg & PORT_CONNECT) {
            if (port->port_cap->speeds[id] == USB_SPEED_LOW) status |= USB_PORT_STAT_LOW_SPEED;
            if (port->port_cap->speeds[id] == USB_SPEED_HIGH) status |= USB_PORT_STAT_HIGH_SPEED;
        }
    }
    struct usb_port_status result = {
        .wPortStatus = cpu_to_le16(status), .wPortChange = cpu_to_le16(change),
    };
    unsigned int size = 4;
    if (value == HUB_EXT_PORT_STATUS) {
        if (!ss || len < sizeof(result) || port->rhub->min_rev < 0x10) return -EPIPE;
        u32 lanes = readl(port->addr + 2) >> 16;
        result.dwExtPortStatus = cpu_to_le32(id | (id << 4) | ((lanes & 0xff) << 8));
        size = sizeof(result);
    } else if (value) return -EPIPE;
    memcpy(buf, &result, size);
    return size;
}

static u32 xhci_port_state_to_neutral(u32 portsc)
{
    const u32 ro = PORT_CONNECT | PORT_OC | (15u << 10) | BIT(30);
    const u32 rws = PORT_PLS_MASK | PORT_POWER | (3u << 14) | (7u << 25);
    return portsc & (ro | rws);
}

int xhci_hub_control(struct usb_hcd *hcd, u16 type, u16 value, u16 index, char *buf, u16 len)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_hub *rhub = xhci_get_rhub(hcd);
    if (type == GetHubDescriptor) return xhci_hub_descriptor(xhci, rhub, value, buf, len);
    if (type == GetHubStatus) {
        if (len < 4) return -EPIPE;
        memset(buf, 0, 4);
        return 0;
    }
    if (type == SetHubFeature || type == ClearHubFeature)
        return value <= C_HUB_OVER_CURRENT ? 0 : -EPIPE;
    unsigned int portnum = index & 0xff;
    if (!portnum || portnum > rhub->num_ports) return -EPIPE;
    struct xhci_port *port = rhub->ports[portnum - 1];
    bool ss = rhub->maj_rev == 3;
    unsigned long flags;
    spin_lock_irqsave(&xhci->lock, flags);
    u32 reg = readl(port->addr);
    u32 next = xhci_port_state_to_neutral(reg);
    int rc = 0;
    if (reg == UINT32_MAX) { rc = -ENODEV; goto out; }
    if (type == GetPortStatus) {
        rc = xhci_port_status(port, reg, value, buf, len);
        goto out;
    }
    if (type == SetPortFeature) {
        switch (value) {
        case USB_PORT_FEAT_POWER: next |= PORT_POWER; break;
        case USB_PORT_FEAT_RESET: next |= PORT_RESET; break;
        case USB_PORT_FEAT_BH_PORT_RESET:
            if (!ss) goto stall;
            next |= PORT_WR;
            break;
        case USB_PORT_FEAT_SUSPEND:
            if (ss || !(reg & PORT_PE) || (reg & PORT_RESET)) goto stall;
            next = (next & ~PORT_PLS_MASK) | USB_SS_PORT_LS_U3 | PORT_LINK_STROBE;
            break;
        case USB_PORT_FEAT_LINK_STATE:
            if (!ss || index >> 8 > 15) goto stall;
            next = (next & ~PORT_PLS_MASK) | ((index >> 8) << 5) | PORT_LINK_STROBE;
            break;
        default: goto stall;
        }
    } else if (type == ClearPortFeature) {
        switch (value) {
        case USB_PORT_FEAT_POWER: next &= ~PORT_POWER; break;
        case USB_PORT_FEAT_ENABLE: if (!ss) next |= PORT_PE; break;
        case USB_PORT_FEAT_C_CONNECTION: next |= PORT_CSC; break;
        case USB_PORT_FEAT_C_ENABLE: next |= PORT_PEC; break;
        case USB_PORT_FEAT_C_OVER_CURRENT: next |= PORT_OCC; break;
        case USB_PORT_FEAT_C_RESET: next |= PORT_RC; break;
        case USB_PORT_FEAT_C_BH_PORT_RESET: next |= PORT_WRC; break;
        case USB_PORT_FEAT_C_SUSPEND:
        case USB_PORT_FEAT_C_PORT_LINK_STATE: next |= PORT_PLC; break;
        case USB_PORT_FEAT_C_PORT_CONFIG_ERROR: next |= PORT_CEC; break;
        case USB_PORT_FEAT_SUSPEND:
            if (ss || !(reg & PORT_PE) || (reg & PORT_RESET)) goto stall;
            if ((reg & PORT_PLS_MASK) != USB_SS_PORT_LS_U3) goto out;
            next = (next & ~PORT_PLS_MASK) | (15u << 5) | PORT_LINK_STROBE;
            writel(next, port->addr);
            readl(port->addr);
            spin_unlock_irqrestore(&xhci->lock, flags);
            msleep(20);
            spin_lock_irqsave(&xhci->lock, flags);
            reg = readl(port->addr);
            if (!(reg & PORT_CONNECT) || reg == UINT32_MAX) { rc = -ENODEV; goto out; }
            next = (xhci_port_state_to_neutral(reg) & ~PORT_PLS_MASK) | PORT_LINK_STROBE;
            break;
        default: goto stall;
        }
    } else goto stall;
    writel(next, port->addr);
    readl(port->addr);
    goto out;
stall:
    rc = -EPIPE;
out:
    spin_unlock_irqrestore(&xhci->lock, flags);
    return rc;
}

int xhci_hub_status_data(struct usb_hcd *hcd, char *buf)
{
    struct xhci_hcd *xhci = hcd_to_xhci(hcd);
    struct xhci_hub *hub = xhci_get_rhub(hcd);
    xhci_events(xhci);
    xhci_giveback_urbs(xhci);
    if (__atomic_load_n(&xhci->stop.failed, __ATOMIC_ACQUIRE)) {
        usb_hc_died(hcd);
        return -ESHUTDOWN;
    }
    bool changed = false;
    for (unsigned int i = 0; i < hub->num_ports; ++i) {
        u32 reg = readl(hub->ports[i]->addr);
        u32 mask = PORT_RWC_BITS;
        if (hub->maj_rev == 3) mask &= ~PORT_PEC;
        else mask &= ~(PORT_WRC | PORT_CEC);
        if (!(reg & mask)) continue;
        buf[(i + 1) / 8] |= BIT((i + 1) % 8);
        changed = true;
    }
    return changed ? 1 + hub->num_ports / 8 : 0;
}
