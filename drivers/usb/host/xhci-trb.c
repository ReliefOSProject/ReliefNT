/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"

/* A normal TRB cannot span a 64 KiB boundary, even in a chained TD. */
u32 xhci_boundary_chunk(u64 address,u32 remaining)
{
    u32 chunk=65536u-(u32)(address&65535u);
    if(chunk>remaining)chunk=remaining;
    if(chunk && address>UINT64_MAX-(u64)chunk+1u)return 0;
    return chunk;
}
int xhci_build_normal(u64 data_dma,u32 length,bool input,struct xhci_trb *trb)
{
    if(!trb || length>65536u || (length && (!data_dma ||
        xhci_boundary_chunk(data_dma,length)!=length)))return -EINVAL;
    *trb=(struct xhci_trb){.lo=(u32)data_dma,.hi=(u32)(data_dma>>32),
        .status=length,.control=XHCI_TRB_TYPE(1)|(1u<<5)|(input ? 1u<<2 : 0)};
    return 0;
}
int xhci_build_control(const u8 *setup,u64 data_dma,u16 length,
                       struct xhci_trb *trbs,unsigned *count)
{
    if(!setup || !trbs || !count || (setup[6]|(u16)setup[7]<<8)!=length ||
        (length && (!data_dma || xhci_boundary_chunk(data_dma,length)!=length)))return -EINVAL;
    bool input=(setup[0]&0x80u)!=0;
    u32 lo=(u32)setup[0]|(u32)setup[1]<<8|(u32)setup[2]<<16|(u32)setup[3]<<24;
    u32 hi=(u32)setup[4]|(u32)setup[5]<<8|(u32)setup[6]<<16|(u32)setup[7]<<24;
    trbs[0]=(struct xhci_trb){.lo=lo,.hi=hi,.status=8,
        .control=XHCI_TRB_TYPE(2)|(1u<<6)|((length ? (input ? 3u : 2u) : 0u)<<16)};
    unsigned n=1;
    if(length)trbs[n++]=(struct xhci_trb){.lo=(u32)data_dma,.hi=(u32)(data_dma>>32),
        .status=length,.control=XHCI_TRB_TYPE(3)|(input ? ((1u<<16)|(1u<<2)) : 0)};
    trbs[n++]=(struct xhci_trb){.control=XHCI_TRB_TYPE(4)|(1u<<5)|(!length || !input ? 1u<<16 : 0)};
    *count=n;
    return 0;
}
