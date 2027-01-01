/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

/* Validate the mandatory register sets against the PCI BAR. xHCI 1.2c
 * section 5.1 requires masking reserved bits read from DBOFF and RTSOFF. */
int xhci_geometry_init(uint32_t cap_length,uint32_t hcs,uint32_t doorbells,
                       uint32_t runtime,uint32_t bar_bytes,struct xhci_geometry *geometry)
{
    unsigned ports=hcs>>24,slots=hcs&255u,intrs=(hcs>>8)&0x7ffu;
    doorbells&=~3u;runtime&=~31u;
    if(!geometry || cap_length<0x20 || cap_length>0xff || (cap_length&3u) ||
       !ports || !slots || !intrs || intrs>1024 || !doorbells || !runtime)
        return -EINVAL;
    uint64_t port_end=(uint64_t)cap_length+0x400u+16u*ports;
    uint64_t doorbell_end=(uint64_t)doorbells+4u*(slots+1u);
    uint64_t runtime_end=(uint64_t)runtime+0x20u+32u*intrs;
    if(port_end>bar_bytes || doorbell_end>bar_bytes || runtime_end>bar_bytes)
        return -EOPNOTSUPP;
    if(doorbells<port_end || runtime<port_end ||
       ((uint64_t)doorbells<runtime_end && (uint64_t)runtime<doorbell_end))return -EINVAL;
    *geometry=(struct xhci_geometry){.operational=cap_length,.port_end=(uint32_t)port_end,
        .doorbells=doorbells,.doorbell_end=(uint32_t)doorbell_end,
        .runtime=runtime,.runtime_end=(uint32_t)runtime_end,.bar_bytes=bar_bytes};
    return 0;
}

int xhci_mmio_address(volatile uint8_t *mapping,uint32_t offset,uint64_t value,bool ac64)
{
    if(!mapping || (offset&7u) || (!ac64 && value>UINT32_MAX))return -EINVAL;
    if(ac64) {
        volatile uint64_t *reg=(volatile uint64_t *)(mapping+offset);
        *reg=value;(void)*reg;
    } else {
        volatile uint32_t *reg=(volatile uint32_t *)(mapping+offset);
        *reg=(uint32_t)value;(void)*reg;
    }
    return 0;
}
