/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"

/** @brief Convert the PSI mantissa and decimal exponent to advertised bit/s. */
static u64 psi_rate(u32 psi)
{
    static const u64 factor[]={1u,1000u,1000000u,1000000000u};
    return (u64)(psi>>16)*factor[(psi>>4)&3u];
}

/** Only link rates for which this driver implements the endpoint semantics
 * become usable. Unknown PSI IDs stay unavailable, not guessed from PSIV. */
static void accept_speed(struct xhci_port_cap *protocol, u8 id, u32 psi)
{
    u64 rate=psi_rate(psi);u8 normalized=0xff;
    unsigned link=(psi>>14)&3u;
    bool full_duplex=(psi&(1u<<8))!=0;
    if (protocol->major==2 && !link && !full_duplex) {
        if (rate==12000000u) normalized=USB_SPEED_FULL;
        else if (rate==1500000u) normalized=USB_SPEED_LOW;
        else if (rate==480000000u) normalized=USB_SPEED_HIGH;
    } else if (protocol->major==3 && full_duplex) {
        /* Some controllers leave LP clear for SuperSpeedPlus. */
        if (!link && rate==10000000000ull) link=1;
        if (!link && rate==5000000000ull) normalized=USB_SPEED_SUPER;
        else if (link==1 && protocol->minor>=0x10 &&
                 (rate==10000000000ull || (protocol->minor==0x20 && rate==20000000000ull)))
            normalized=USB_SPEED_SUPER_PLUS;
    }
    if (normalized!=0xff) {
        protocol->valid_speeds|=(u16)(1u<<id);
        protocol->speeds[id]=normalized;protocol->rates[id]=rate;
    }
}

int xhci_protocol_parse(const volatile u32 *registers, u32 bytes,
                        u32 first, u8 max_ports, struct xhci_port_cap *ports)
{
    if (!registers || !ports || !max_ports || !first || (first&3u)) return -EINVAL;
    __builtin_memset(ports,0,(u32)max_ports*sizeof(*ports));
    u32 offset=first;
    while (offset) {
        if (offset>bytes || bytes-offset<4) return -EINVAL;
        u32 head=registers[offset/4u], next=(head>>8)&255u;
        u32 advance=next*4u;
        if (advance && (advance>bytes-offset || advance<4u)) return -EINVAL;
        if ((head&255u)==2u) {
            if (bytes-offset<16u) return -EINVAL;
            u32 name=registers[offset/4u+1u], range=registers[offset/4u+2u];
            u32 count=range>>28, length=16u+count*4u;
            if (length>bytes-offset || (advance && advance<length)) return -EINVAL;
            unsigned start=range&255u, n=(range>>8)&255u;
            if (!start || !n || start>max_ports || n>max_ports-start+1u) return -EINVAL;
            struct xhci_port_cap p={.major=(u8)(head>>24),.minor=(u8)(head>>16),
                .slot_type=(u8)(registers[offset/4u+3u]&31u)};
            if (!p.major) return -EINVAL;
            for (unsigned i=start-1u;i<start-1u+n;++i) if (ports[i].major) return -EINVAL;
            if (name==0x20425355u && (p.major==2 || p.major==3)) {
                /* Match Linux's BCD correction for USB 3.x controllers that
                 * advertise USB 3.1/3.2 with minor revisions 0x01/0x02. */
                if (p.major==3 && p.minor>0 && p.minor<0x10)
                    p.minor<<=4;
                if ((p.major==2 && p.minor!=0) || (p.major==3 &&
                    p.minor!=0 && p.minor!=0x10 && p.minor!=0x20)) return -EINVAL;
                if (!count) {
                    if (p.major==2) {
                        accept_speed(&p,1,(12u<<16)|(2u<<4)|1u);
                        accept_speed(&p,2,(1500u<<16)|(1u<<4)|2u);
                        accept_speed(&p,3,(480u<<16)|(2u<<4)|3u);
                    } else {
                        accept_speed(&p,4,(5u<<16)|(1u<<8)|(3u<<4)|4u);
                        if (p.minor>=0x10)
                            accept_speed(&p,5,(10u<<16)|(1u<<14)|(1u<<8)|(3u<<4)|5u);
                        if (p.minor==0x20) {
                            accept_speed(&p,6,(10u<<16)|(1u<<14)|(1u<<8)|(3u<<4)|6u);
                            accept_speed(&p,7,(20u<<16)|(1u<<14)|(1u<<8)|(3u<<4)|7u);
                        }
                    }
                } else {
                    u16 seen=0;
                    p.psi_count=(u8)count;
                    for (unsigned i=0;i<count;++i) p.psi[i]=registers[offset/4u+4u+i];
                    for (unsigned i=0;i<count;++i) {
                        /* xHCI 1.2c 5.1: mask RsvdP before evaluation while
                         * preserving the original dword in the capability. */
                        u32 psi=p.psi[i]&~(31u<<9);
                        unsigned id=psi&15u, type=(psi>>6)&3u;
                        if (!id || !(psi>>16) || type==1 || type==3 ||
                            (seen&(1u<<id))) return -EINVAL;
                        seen|=(u16)(1u<<id);
                        if (type==2) {
                            if (++i>=count) return -EINVAL;
                            u32 tx=p.psi[i]&~(31u<<9);
                            if ((tx&15u)!=id || ((tx>>6)&3u)!=3 || !(tx>>16) ||
                                ((tx^psi)&((3u<<14)|(1u<<8)))) return -EINVAL;
                            /* Asymmetric links are recognized but unsupported. */
                        } else accept_speed(&p,(u8)id,psi);
                    }
                }
            }
            for (unsigned i=start-1u;i<start-1u+n;++i) ports[i]=p;
        }
        offset=advance ? offset+advance : 0;
    }
    return 0;
}
