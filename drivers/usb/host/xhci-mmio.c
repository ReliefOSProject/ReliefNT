/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"

/* Validate the mandatory register sets against the PCI BAR. xHCI 1.2c
 * section 5.1 requires masking reserved bits read from DBOFF and RTSOFF. */
int xhci_geometry_init(u32 cap_length,u32 hcs,u32 doorbells,
                       u32 runtime,u32 bar_bytes,struct xhci_geometry *geometry)
{
    unsigned ports=hcs>>24,slots=hcs&255u,intrs=(hcs>>8)&0x7ffu;
    doorbells&=~3u;runtime&=~31u;
    if(!geometry || cap_length<0x20 || cap_length>0xff || (cap_length&3u) ||
       !ports || !slots || !intrs || intrs>1024 || !doorbells || !runtime)
        return -EINVAL;
    u64 port_end=(u64)cap_length+0x400u+16u*ports;
    u64 doorbell_end=(u64)doorbells+4u*(slots+1u);
    u64 runtime_end=(u64)runtime+0x20u+32u*intrs;
    if(port_end>bar_bytes || doorbell_end>bar_bytes || runtime_end>bar_bytes)
        return -EOPNOTSUPP;
    if(doorbells<port_end || runtime<port_end ||
       ((u64)doorbells<runtime_end && (u64)runtime<doorbell_end))return -EINVAL;
    *geometry=(struct xhci_geometry){.operational=cap_length,.port_end=(u32)port_end,
        .doorbells=doorbells,.doorbell_end=(u32)doorbell_end,
        .runtime=runtime,.runtime_end=(u32)runtime_end,.bar_bytes=bar_bytes};
    return 0;
}

int xhci_mmio_address(volatile u8 *mapping,u32 offset,u64 value,bool ac64)
{
    if(!mapping || (offset&7u) || (!ac64 && value>UINT32_MAX))return -EINVAL;
    if(ac64) {
        volatile u64 *reg=(volatile u64 *)(mapping+offset);
        *reg=value;(void)*reg;
    } else {
        volatile u32 *reg=(volatile u32 *)(mapping+offset);
        *reg=(u32)value;(void)*reg;
    }
    return 0;
}
