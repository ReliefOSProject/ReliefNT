/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"

/* Form an Address Device input context for a directly attached function.
 * Context entries are independently 32 or 64 bytes, selected by CSZ. */
int xhci_context_address(u32 *context, u32 bytes, unsigned stride,
                         u8 speed_id, u8 root_port, u16 packet,
                         u64 endpoint_ring)
{
    if (!context || (stride!=32 && stride!=64) || bytes<33u*stride ||
        !speed_id || speed_id>15 || !root_port || !endpoint_ring ||
        (endpoint_ring&15u) || (packet!=8 && packet!=16 && packet!=32 &&
        packet!=64 && packet!=512)) return -EINVAL;
    __builtin_memset(context,0,33u*stride);
    unsigned index=stride/4u;
    u32 *slot=context+index, *ep0=context+2u*index;
    context[1]=3u; /* Add Slot and Endpoint 0, no Drop flags. */
    slot[0]=(1u<<27)|((u32)speed_id<<20);
    slot[1]=(u32)root_port<<16;
    ep0[1]=((u32)packet<<16)|(4u<<3)|(3u<<1);
    ep0[2]=(u32)endpoint_ring|1u;
    ep0[3]=(u32)(endpoint_ring>>32);
    ep0[4]=8u;
    return 0;
}

int xhci_context_endpoint(u32 *context, u32 bytes, unsigned stride,
                          u8 speed, const struct usb_host_endpoint *endpoint,
                          bool interrupt, u64 endpoint_ring)
{
    if (!context || !endpoint || (stride!=32 && stride!=64) || bytes<33u*stride ||
        speed == USB_SPEED_UNKNOWN || speed == USB_SPEED_WIRELESS || speed > USB_SPEED_SUPER_PLUS || !endpoint_ring || (endpoint_ring&15u) ||
        !(endpoint->desc.bEndpointAddress&15u) || (endpoint->desc.bEndpointAddress&0x70u) || !usb_endpoint_maxp(&endpoint->desc) ||
        usb_endpoint_maxp(&endpoint->desc)>1024 || endpoint->ss_ep_comp.bMaxBurst>15 ||
        (speed<USB_SPEED_SUPER && endpoint->ss_ep_comp.bMaxBurst) ||
        (interrupt && !endpoint->desc.bInterval) ||
        (interrupt && speed>=USB_SPEED_HIGH && endpoint->desc.bInterval>16) ||
        (interrupt && speed>=USB_SPEED_SUPER && (!le16_to_cpu(endpoint->ss_ep_comp.wBytesPerInterval) ||
            le16_to_cpu(endpoint->ss_ep_comp.wBytesPerInterval)>(u32)usb_endpoint_maxp(&endpoint->desc)*(endpoint->ss_ep_comp.bMaxBurst+1u))))
        return -EINVAL;
    unsigned dci=(endpoint->desc.bEndpointAddress&15u)*2u+((endpoint->desc.bEndpointAddress&0x80u)!=0);
    if (context[1]&(1u<<dci)) return -EINVAL;
    unsigned interval=0;
    if (interrupt) {
        if (speed>=USB_SPEED_HIGH) interval=endpoint->desc.bInterval-1u;
        else {
            unsigned value=endpoint->desc.bInterval;
            while (value>1u) {value>>=1;++interval;}
            interval+=3u;
        }
    }
    unsigned index=stride/4u;
    u32 *slot=context+index, *entry=context+(dci+1u)*index;
    __builtin_memset(entry,0,stride);
    u32 type = (interrupt ? 3u : 2u) | (usb_endpoint_dir_in(&endpoint->desc) ? 4u : 0u);
    u32 payload=interrupt ? (speed>=USB_SPEED_SUPER ? le16_to_cpu(endpoint->ss_ep_comp.wBytesPerInterval) : usb_endpoint_maxp(&endpoint->desc)) : 0;
    entry[0]=interval<<16;
    entry[1]=((u32)usb_endpoint_maxp(&endpoint->desc)<<16)|((u32)endpoint->ss_ep_comp.bMaxBurst<<8)|(type<<3)|(3u<<1);
    entry[2]=(u32)endpoint_ring|1u;entry[3]=(u32)(endpoint_ring>>32);
    entry[4]=(payload<<16)|usb_endpoint_maxp(&endpoint->desc);
    if ((slot[0]>>27)<dci) slot[0]=(slot[0]&~(31u<<27))|(dci<<27);
    context[1]|=1u<<dci;
    return 0;
}

/* Set DCBAA[0] only after validating and filling all scratchpad pointers.
 * This implementation uses 4 KiB xhci pages and a single-page array. */
int xhci_scratchpad_layout(u64 *dcbaa, u64 *array, u32 count,
                           u64 array_dma, u64 pages_dma, bool ac64)
{
    if (!dcbaa) return -EINVAL;
    if (!count) { dcbaa[0]=0;return 0; }
    if (!array || !array_dma || !pages_dma || count>512 || (array_dma&63u) ||
        (pages_dma&4095u) || (array_dma&4095u)+(u64)count*8u>4096u ||
        array_dma>UINT64_MAX-(u64)count*8u+1u ||
        pages_dma>UINT64_MAX-(u64)count*4096u+1u) return -EINVAL;
    u64 mask=ac64 ? UINT64_MAX : UINT32_MAX;
    if (array_dma>mask-(u64)count*8u+1u ||
        pages_dma>mask-(u64)count*4096u+1u) return -EINVAL;
    for (u32 i=0;i<count;++i) array[i]=pages_dma+(u64)i*4096u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    dcbaa[0]=array_dma;
    return 0;
}
