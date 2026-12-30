/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include "xhci.h"
#include <linux/printk.h>

#define XHCI_STATUS_FATAL ((1u<<2)|(1u<<12))
#define PANTHER_POINT_USB3_PSSEN 0xd8u
#define PANTHER_POINT_USB3_PRM 0xdcu
#define PANTHER_POINT_USB3_PORTS 0x0fu

/* Intel 7 Series/C216 datasheet 326776, §17.1.35–36: the OS may enable
 * SuperSpeed terminations on the ports permitted by the firmware. This is
 * independent of XUSB2PR; never reroute live EHCI USB2 devices here. */
static void enable_panther_point_superspeed(struct pci_dev *pci)
{
    if(pci->vendor!=0x8086u || pci->device!=0x1e31u)return;
    u32 permitted;
    if (pci_read_config_dword(pci, PANTHER_POINT_USB3_PRM, &permitted)) return;
    if(permitted==UINT32_MAX || !(permitted&=PANTHER_POINT_USB3_PORTS))return;
    u32 enable;
    if (pci_read_config_dword(pci, PANTHER_POINT_USB3_PSSEN, &enable)) return;
    if(enable==UINT32_MAX || (enable&permitted)==permitted)return;
    pci_write_config_dword(pci, PANTHER_POINT_USB3_PSSEN, enable | permitted);
    u32 active;
    if (pci_read_config_dword(pci, PANTHER_POINT_USB3_PSSEN, &active)) return;
    if(active==UINT32_MAX || (active&permitted)!=permitted)
        pr_warn("[usb] xHCI pci=%u:%u.%u SuperSpeed enable incomplete mask=%x readback=%x\n",
                     pci->bus->number, PCI_SLOT(pci->devfn), PCI_FUNC(pci->devfn),permitted,active);
    else
        pr_info("[usb] xHCI pci=%u:%u.%u SuperSpeed ports enabled mask=%x\n",
                     pci->bus->number, PCI_SLOT(pci->devfn), PCI_FUNC(pci->devfn),active&PANTHER_POINT_USB3_PORTS);
}

/* Unlike a generic register wait, start-up must reject fatal status even if
 * HCH has already cleared, or while it remains set waiting for RUN. */
static int wait_running(struct xhci_hcd *xhci,u32 status_offset)
{
    u32 status;
    int rc = read_poll_timeout_atomic(xhci_read, status,
             (status & XHCI_STATUS_FATAL) || !(status & 1), 1, 1000000, false, xhci, status_offset);
    return status & XHCI_STATUS_FATAL ? -EIO : rc;
}

int xhci_start_rings(struct xhci_hcd *xhci)
{
    u16 pci_command;
    if(!xhci || !xhci->owned || !xhci->stop.stopped)return -EINVAL;
    struct pci_dev *pci = xhci->pdev;
    u32 op=xhci->operational,rt=xhci->runtime;
    /* All xhci-visible structures are initialized while HALT and bus
     * mastering are confirmed. Once BME may be enabled, cleanup must halt and
     * disable it again before any of that memory can be released. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    xhci->stop.stopped=false;
    __atomic_store_n(&xhci->stop.failed,false,__ATOMIC_RELEASE);
    pci_set_master(pci);
    if (pci_read_config_word(pci, PCI_COMMAND, &pci_command) || pci_command == UINT16_MAX ||
        (pci_command & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
                       (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) {
        __atomic_store_n(&xhci->stop.failed,true,__ATOMIC_RELEASE);return -EIO;
    }
    xhci_write64(xhci,op+0x30u,xhci->dcbaa.physical);
    xhci_write64(xhci,op+0x18u,xhci->commands.physical|1u);
    if (__atomic_load_n(&xhci->stop.failed,__ATOMIC_ACQUIRE))return -EIO;
    xhci_write(xhci,op+0x38u,xhci->max_slots);
    xhci_write(xhci,rt+0x20u,0);
    xhci_write(xhci,rt+0x28u,1);
    xhci_write64(xhci,rt+0x38u,xhci->events.physical);
    if (__atomic_load_n(&xhci->stop.failed,__ATOMIC_ACQUIRE))return -EIO;
    /* ERSTBA activates the event-ring state machine, which may fetch DMA
     * immediately, even while the controller itself is halted. */
    xhci_write64(xhci,rt+0x30u,xhci->erst.physical);
    if (__atomic_load_n(&xhci->stop.failed,__ATOMIC_ACQUIRE))return -EIO;
    if (xhci_read(xhci,op+4u)&XHCI_STATUS_FATAL) {
        __atomic_store_n(&xhci->stop.failed,true,__ATOMIC_RELEASE);return -EIO;
    }
    xhci_write(xhci,op,1u);
    int rc=wait_running(xhci,op+4u);
    if(rc)__atomic_store_n(&xhci->stop.failed,true,__ATOMIC_RELEASE);
    else enable_panther_point_superspeed(pci);
    return rc;
}
