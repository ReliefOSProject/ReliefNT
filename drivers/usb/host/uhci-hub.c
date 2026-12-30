/* SPDX-License-Identifier: Apache-2.0 */
#include "uhci-hcd.h"

int uhci_hub_status_data(struct usb_hcd *hcd, char *buf)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    if (!uhci->running) return 0;
    uhci_scan_schedule(uhci);
    u8 changes = 0;
    for (unsigned int n = 0; n < uhci->rh_numports; ++n) {
        u16 val = uhci_readw(uhci, USBPORTSC1 + 2 * n);
        if ((val & USBPORTSC_RWC) || test_bit(n, &uhci->port_c_reset) ||
            test_bit(n, &uhci->port_c_suspend)) changes |= BIT(n + 1);
    }
    buf[0] = changes;
    return !!changes;
}

static int uhci_reset_port(struct uhci_hcd *uhci, unsigned int n)
{
    unsigned int reg = USBPORTSC1 + n * 2;
    u16 val = uhci_readw(uhci, reg);
    if (!(val & USBPORTSC_CCS)) return -ENODEV;
    uhci_writew(uhci, (val & ~USBPORTSC_RWC) | USBPORTSC_PR, reg);
    msleep(50);
    val = uhci_readw(uhci, reg) & ~(USBPORTSC_RWC | USBPORTSC_PR);
    uhci_writew(uhci, val, reg);
    udelay(15);
    val = uhci_readw(uhci, reg) & ~USBPORTSC_RWC;
    if (!(val & USBPORTSC_CCS)) return -ENODEV;
    uhci_writew(uhci, val | USBPORTSC_PE, reg);
    set_bit(n, &uhci->port_c_reset);
    return 0;
}

/** @brief Translate USB hub class requests into UHCI root-port register operations.
 * The write-one-to-clear change bits must survive unrelated feature writes.
 */
int uhci_hub_control(struct usb_hcd *hcd, u16 request, u16 value, u16 index, char *buf, u16 len)
{
    struct uhci_hcd *uhci = hcd_to_uhci(hcd);
    if (!uhci->running) return -ESHUTDOWN;
    if (request == GetHubDescriptor) {
        struct usb_hub_descriptor desc = {
            .bDescLength = 9, .bDescriptorType = USB_DT_HUB, .bNbrPorts = uhci->rh_numports,
            .wHubCharacteristics = cpu_to_le16(HUB_CHAR_NO_LPSM | HUB_CHAR_INDV_PORT_OCPM),
        };
        desc.u.hs.DeviceRemovable[1] = 0xff;
        memcpy(buf, &desc, len < desc.bDescLength ? len : desc.bDescLength);
        return 0;
    }
    if (request == GetHubStatus) {
        if (len < 4) return -EPIPE;
        memset(buf, 0, 4);
        return 0;
    }
    if (request == ClearHubFeature || request == SetHubFeature)
        return value > C_HUB_OVER_CURRENT ? -EPIPE : 0;
    if (!index || index > uhci->rh_numports) return -EPIPE;
    unsigned int n = index - 1, reg = USBPORTSC1 + 2 * n;
    u16 raw = uhci_readw(uhci, reg);
    u16 val = raw & ~USBPORTSC_RWC;
    if (request == GetPortStatus) {
        if (len < 4) return -EPIPE;
        unsigned int status = USB_PORT_STAT_POWER;
        unsigned int change = 0;
        if (raw & USBPORTSC_CCS) status |= USB_PORT_STAT_CONNECTION;
        if (raw & USBPORTSC_PE) status |= USB_PORT_STAT_ENABLE;
        if (raw & USBPORTSC_LSDA) status |= USB_PORT_STAT_LOW_SPEED;
        if (raw & USBPORTSC_PR) status |= USB_PORT_STAT_RESET;
        if (raw & USBPORTSC_SUSP) status |= USB_PORT_STAT_SUSPEND;
        if (raw & USBPORTSC_OC) status |= USB_PORT_STAT_OVERCURRENT;
        if (raw & USBPORTSC_CSC) change |= USB_PORT_STAT_C_CONNECTION;
        if (raw & USBPORTSC_PEC) change |= USB_PORT_STAT_C_ENABLE;
        if (raw & USBPORTSC_OCC) change |= USB_PORT_STAT_C_OVERCURRENT;
        if (test_bit(n, &uhci->port_c_reset)) change |= USB_PORT_STAT_C_RESET;
        if (test_bit(n, &uhci->port_c_suspend)) change |= USB_PORT_STAT_C_SUSPEND;
        struct usb_port_status response = {
            .wPortStatus = cpu_to_le16(status), .wPortChange = cpu_to_le16(change),
        };
        memcpy(buf, &response, 4);
        return 0;
    }
    if (request == SetPortFeature) {
        switch (value) {
        case USB_PORT_FEAT_POWER: return 0;
        case USB_PORT_FEAT_RESET: return uhci_reset_port(uhci, n);
        case USB_PORT_FEAT_SUSPEND: val |= USBPORTSC_SUSP; break;
        default: return -EPIPE;
        }
    } else if (request == ClearPortFeature) {
        switch (value) {
        case USB_PORT_FEAT_POWER: return 0;
        case USB_PORT_FEAT_ENABLE: val &= ~(USBPORTSC_PE | USBPORTSC_SUSP | USBPORTSC_RD); break;
        case USB_PORT_FEAT_C_CONNECTION: val |= USBPORTSC_CSC; break;
        case USB_PORT_FEAT_C_ENABLE: val |= USBPORTSC_PEC; break;
        case USB_PORT_FEAT_C_OVER_CURRENT: val |= USBPORTSC_OCC; break;
        case USB_PORT_FEAT_C_RESET: clear_bit(n, &uhci->port_c_reset); return 0;
        case USB_PORT_FEAT_C_SUSPEND: clear_bit(n, &uhci->port_c_suspend); return 0;
        case USB_PORT_FEAT_SUSPEND:
            if (!(val & USBPORTSC_SUSP)) return 0;
            uhci_writew(uhci, val | USBPORTSC_RD, reg);
            msleep(20);
            val = uhci_readw(uhci, reg) & ~(USBPORTSC_RWC | USBPORTSC_RD | USBPORTSC_SUSP);
            set_bit(n, &uhci->port_c_suspend);
            break;
        default: return -EPIPE;
        }
    } else return -EPIPE;
    uhci_writew(uhci, val, reg);
    return 0;
}
