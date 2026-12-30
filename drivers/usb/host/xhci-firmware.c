/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include "xhci.h"

static bool intersects(u32 offset,u32 length,u64 start,u64 end)
{return (u64)offset<end && (u64)offset+length>start;}

/* Extended capabilities must not alias xhci registers that the driver
 * may read/write in a different role, including a record straddling them. */
static bool overlaps_live(u32 offset,u32 length,const struct xhci_geometry *geometry)
{
    u64 op=geometry->operational;
    return intersects(offset,length,0,0x20u) ||
        intersects(offset,length,op,op+0x0cu) ||
        intersects(offset,length,op+0x14u,op+0x20u) ||
        intersects(offset,length,op+0x30u,op+0x3cu) ||
        intersects(offset,length,op+0x400u,geometry->port_end) ||
        intersects(offset,length,geometry->doorbells,geometry->doorbell_end) ||
        intersects(offset,length,geometry->runtime,geometry->runtime_end);
}

/* Do not touch an advertised capability outside the mapped PCI BAR or
 * overlapping active register sets before firmware handoff. */
int xhci_firmware_extent(xhci_firmware_reader read, void *context,
                         const struct xhci_geometry *geometry, u32 hcc,
                         u32 *legacy, u32 *extent)
{
    if (!read || !geometry || geometry->bar_bytes<0x20u || !legacy || !extent) return -EINVAL;
    u32 limit=geometry->bar_bytes;
    *legacy=0;*extent=0x20;
    u32 offset=(hcc>>16)*4u;
    for (unsigned count=0;offset;++count) {
        if (count==1024 || offset<0x20 || offset>UINT32_MAX-8u) return -EINVAL;
        if(offset>limit-4u)return -EOPNOTSUPP;
        if(overlaps_live(offset,4u,geometry))return -EINVAL;
        u32 header;int rc=read(context,offset,&header);if(rc)return rc;
        u32 length=4;
        if ((header&255u)==1u) {
            if (*legacy) return -EINVAL;
            /* The adjacent legacy control/status register must also exist. */
            if(offset>limit-8u)return -EOPNOTSUPP;
            if(overlaps_live(offset,8u,geometry))return -EINVAL;
            u32 control;rc=read(context,offset+4u,&control);if(rc)return rc;
            *legacy=offset;length=8;
        } else if ((header&255u)==2u) {
            if(offset>limit-16u)return -EOPNOTSUPP;
            if(overlaps_live(offset,16u,geometry))return -EINVAL;
            u32 range;rc=read(context,offset+8u,&range);if(rc)return rc;
            length=16u+(range>>28)*4u;
        }
        if (offset>UINT32_MAX-length) return -EINVAL;
        if (length>limit-offset) return -EOPNOTSUPP;
        if (overlaps_live(offset,length,geometry))return -EINVAL;
        if (offset+length>*extent) *extent=offset+length;
        u32 next=((header>>8)&255u)*4u;
        if (!next) break;
        if (next<length || offset>UINT32_MAX-next) return -EINVAL;
        offset+=next;
    }
    return 0;
}

int xhci_firmware_handoff(xhci_firmware_reader read,xhci_firmware_writer8 write8,
                          xhci_firmware_writer32 write32,void *context,
                          u32 legacy,bool *acquired)
{
    if(!read || !write8 || !write32 || !acquired)return -EINVAL;
    *acquired=false;
    if(!legacy){*acquired=true;return 0;}
    int rc;
    u32 value;rc=read(context,legacy,&value);if(rc)return rc;
    u8 original=(u8)(value>>24);
    /* The BIOS and OS semaphores are separately writable bytes. */
    rc=write8(context,legacy+3u,original|1u);if(rc)return rc;
    for(unsigned spin=0;;++spin) {
        rc=read(context,legacy,&value);
        if(rc){(void)write8(context,legacy+3u,original);return rc;}
        if((value&(1u<<24)) && !(value&(1u<<16)))break;
        if (spin == 1000000) {
            rc=write8(context,legacy+3u,original);
            return rc ? rc : -EBUSY;
        }
        udelay(1);
    }
    *acquired=true;
    return write32(context,legacy+4u,0xe0000000u);
}
