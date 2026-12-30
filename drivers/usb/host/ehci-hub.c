/* SPDX-License-Identifier: Apache-2.0 */
#include "ehci.h"

/** @brief Write only intentional port changes without echoing W1C status. */
static void port_update(struct ehci_hcd *controller, unsigned port,
                          uint32_t set, uint32_t clear, uint32_t acknowledge)
{
    uint32_t offset=EHCI_PORTSC+4u*port;
    uint32_t value=ehci_read(controller,offset)&~EHCI_PORT_W1C;
    ehci_write(controller,offset,(value&~clear)|set|(acknowledge&EHCI_PORT_W1C));
}

/** @brief Reset a high-speed root port, handing full/low-speed devices to companions. */
static int root_reset(struct ehci_hcd *controller, unsigned port)
{
    uint32_t status=ehci_read(controller,EHCI_PORTSC+4u*port);
    if (!(status&EHCI_PORT_CONNECT))return -ENODEV;
    if ((status>>10&3u)==1u) {
        port_update(controller,port,EHCI_PORT_OWNER,0,EHCI_PORT_W1C);return -EOPNOTSUPP;
    }
    port_update(controller,port,EHCI_PORT_RESET,EHCI_PORT_ENABLE|EHCI_PORT_OWNER,EHCI_PORT_W1C);
    msleep(50);
    port_update(controller,port,0,EHCI_PORT_RESET,0);
    int rc=ehci_wait(controller,EHCI_PORTSC+4u*port,EHCI_PORT_RESET,0,100);
    if(rc)return rc;
    msleep(10);
    status=ehci_read(controller,EHCI_PORTSC+4u*port);
    if (!(status&EHCI_PORT_CONNECT))return -ENODEV;
    if (!(status&EHCI_PORT_ENABLE)) {
        port_update(controller,port,EHCI_PORT_OWNER,0,EHCI_PORT_W1C);return -EOPNOTSUPP;
    }
    port_update(controller,port,0,0,EHCI_PORT_W1C);
    return 0;
}


int ehci_hub_status_data(struct usb_hcd *hcd, char *buf)
{
    struct ehci_hcd *ehci = hcd_to_ehci(hcd);
    u32 status = ehci_read(ehci, EHCI_STATUS);
    if (status & BIT(4)) ehci->failed = true;
    ehci_write(ehci, EHCI_STATUS, status & 0x3f);
    ehci_scan_async(ehci);
    ehci_scan_intr(ehci);
    if (ehci->failed) { usb_hc_died(hcd); return -ESHUTDOWN; }
    bool changed = false;
    for (unsigned int n = 0; n < ehci->port_count; ++n) {
        u32 port = ehci_read(ehci, EHCI_PORTSC + 4 * n);
        if (ehci->failed || (port & EHCI_PORT_W1C) || test_bit(n, &ehci->port_c_reset) ||
            test_bit(n, &ehci->port_c_suspend)) {
            buf[(n + 1) / 8] |= BIT((n + 1) % 8);
            changed = true;
        }
    }
    return changed ? (ehci->port_count + 8) / 8 : 0;
}

static int ehci_port_status(struct ehci_hcd *ehci, unsigned int n, char *buf, u16 len)
{
    if (len < 4) return -EPIPE;
    u32 port = ehci_read(ehci, EHCI_PORTSC + 4 * n);
    u16 status = 0, change = 0;
    if (ehci->failed) port = EHCI_PORT_CHANGE;
    if (!(port & EHCI_PORT_OWNER)) {
        if (port & EHCI_PORT_CONNECT) status |= USB_PORT_STAT_CONNECTION | USB_PORT_STAT_HIGH_SPEED;
        if (port & EHCI_PORT_ENABLE) status |= USB_PORT_STAT_ENABLE;
        if (port & EHCI_PORT_RESET) status |= USB_PORT_STAT_RESET;
        if (port & BIT(7)) status |= USB_PORT_STAT_SUSPEND;
        if (port & BIT(4)) status |= USB_PORT_STAT_OVERCURRENT;
    }
    if (!ehci->per_port_power || (port & EHCI_PORT_POWER)) status |= USB_PORT_STAT_POWER;
    if (port & EHCI_PORT_CHANGE) change |= USB_PORT_STAT_C_CONNECTION;
    if (port & BIT(3)) change |= USB_PORT_STAT_C_ENABLE;
    if (port & BIT(5)) change |= USB_PORT_STAT_C_OVERCURRENT;
    if (test_bit(n, &ehci->port_c_reset)) change |= USB_PORT_STAT_C_RESET;
    if (test_bit(n, &ehci->port_c_suspend)) change |= USB_PORT_STAT_C_SUSPEND;
    struct usb_port_status ps = {.wPortStatus = cpu_to_le16(status), .wPortChange = cpu_to_le16(change)};
    memcpy(buf, &ps, 4);
    return 0;
}

int ehci_hub_control(struct usb_hcd *hcd, u16 request, u16 value, u16 index, char *buf, u16 len)
{
    struct ehci_hcd *ehci = hcd_to_ehci(hcd);
    if (request == GetHubDescriptor) {
        unsigned int bytes = ehci->port_count / 8 + 1;
        struct usb_hub_descriptor desc = {
            .bDescLength = USB_DT_HUB_NONVAR_SIZE + 2 * bytes,
            .bDescriptorType = USB_DT_HUB, .bNbrPorts = ehci->port_count,
            .wHubCharacteristics = cpu_to_le16(HUB_CHAR_INDV_PORT_OCPM |
                                   (ehci->per_port_power ? HUB_CHAR_INDV_PORT_LPSM : HUB_CHAR_NO_LPSM)),
            .bPwrOn2PwrGood = 10,
        };
        memset((u8 *)&desc.u + bytes, 0xff, bytes);
        memcpy(buf, &desc, len < desc.bDescLength ? len : desc.bDescLength);
        return 0;
    }
    if (request == GetHubStatus) {
        if (len < 4) return -EPIPE;
        memset(buf, 0, 4);
        return 0;
    }
    if (request == SetHubFeature || request == ClearHubFeature)
        return value <= C_HUB_OVER_CURRENT ? 0 : -EPIPE;
    if (!index || index > ehci->port_count) return -EPIPE;
    unsigned int n = index - 1;
    if (request == GetPortStatus) return ehci_port_status(ehci, n, buf, len);
    if (ehci->failed) return -ESHUTDOWN;
    if (request == SetPortFeature) {
        switch (value) {
        case USB_PORT_FEAT_RESET: {
            int rc = root_reset(ehci, n);
            if (!rc) set_bit(n, &ehci->port_c_reset);
            return rc;
        }
        case USB_PORT_FEAT_POWER:
            if (ehci->per_port_power) port_update(ehci, n, EHCI_PORT_POWER, 0, 0);
            break;
        case USB_PORT_FEAT_SUSPEND: port_update(ehci, n, BIT(7), 0, 0); break;
        default: return -EPIPE;
        }
    } else if (request == ClearPortFeature) {
        switch (value) {
        case USB_PORT_FEAT_ENABLE: port_update(ehci, n, 0, EHCI_PORT_ENABLE, 0); break;
        case USB_PORT_FEAT_C_ENABLE: port_update(ehci, n, 0, 0, BIT(3)); break;
        case USB_PORT_FEAT_C_CONNECTION: port_update(ehci, n, 0, 0, EHCI_PORT_CHANGE); break;
        case USB_PORT_FEAT_C_OVER_CURRENT: port_update(ehci, n, 0, 0, BIT(5)); break;
        case USB_PORT_FEAT_C_RESET: clear_bit(n, &ehci->port_c_reset); break;
        case USB_PORT_FEAT_C_SUSPEND: clear_bit(n, &ehci->port_c_suspend); break;
        case USB_PORT_FEAT_SUSPEND:
            port_update(ehci, n, BIT(6), 0, 0);
            msleep(20);
            port_update(ehci, n, 0, BIT(6) | BIT(7), 0);
            set_bit(n, &ehci->port_c_suspend);
            break;
        case USB_PORT_FEAT_POWER:
            if (ehci->per_port_power) port_update(ehci, n, 0, EHCI_PORT_POWER, 0);
            break;
        default: return -EPIPE;
        }
    } else return -EPIPE;
    return 0;
}
