/* SPDX-License-Identifier: Apache-2.0 */
#include "ehci.h"

/* USB 2.0 sections 5.7.4/5.11.3/11.18: reserve <=80% of a
 * high-speed microframe; use worst-case bit stuffing, a 10us controller
 * allowance per transaction, and the maximum 32 full-speed bit times of hub
 * TT think time. Full-speed transactions sharing a TT frame fit in 125us;
 * low-speed traffic occupies its TT frame alone, bounded to 250us. This avoids
 * FSTNs and gives every split the same SSPLIT/CSPLIT pattern. Treat every
 * high-speed hub as single-TT, including multi-TT hubs in default mode. */
#define HS_PERIODIC_NS 100000u
#define TT_WINDOW_NS 125000u
#define TT_LOW_WINDOW_NS 250000u
#define HOST_DELAY_NS 10000u

/** @brief Ceiling of the worst stuffed payload bit count from USB 2.0 5.11.3. */
static uint32_t stuffed_bits(uint32_t bytes)
{
    return (28u*bytes+2u)/3u;
}

/** @brief Bound one high-speed non-isochronous transaction including host delay. */
static uint32_t hs_ns(uint32_t bytes)
{
    uint32_t bits=55u*8u+4u+stuffed_bits(bytes);
    return (bits*2084u+999u)/1000u+HOST_DELAY_NS;
}

/** @brief Bound all protocol bytes at downstream speed plus TT think time. */
static uint32_t tt_ns(uint8_t speed, uint32_t bytes)
{
    /* USB 2.0 tables 5-6/5-7: at most 19/13 protocol bytes. Charge every
     * byte, including PRE/setup overhead, at the slower downstream rate. */
    uint32_t overhead=speed==USB_SPEED_LOW ? 19u : 13u;
    uint32_t bits=stuffed_bits(overhead+bytes);
    uint32_t wire=speed==USB_SPEED_LOW ? (bits*2000u+2u)/3u : (bits*250u+2u)/3u;
    return wire+HOST_DELAY_NS+2667u;
}

/** @brief Test every due frame's microframe and shared-translator resources. */
static bool fits(const struct ehci_hcd *controller, const struct usb_device *device,
                 const struct ehci_bandwidth *proposed)
{
    for(unsigned frame=proposed->phase;frame<EHCI_FRAME_COUNT;frame+=proposed->period) {
        uint32_t usage[8]={0}, tt=proposed->tt_ns;
        unsigned tt_starts=proposed->tt_ns ? 1u : 0u;
        const struct ehci_qh *qh;
        list_for_each_entry(qh, &controller->intr_qh_list, node) {
            if(!qh->dev || (__atomic_load_n(&qh->dev->state, __ATOMIC_ACQUIRE) == USB_STATE_NOTATTACHED) ||
               (frame & (qh->period-1u))!=qh->phase)continue;
            if(proposed->tt_ns && qh->tt_ns &&
               device->tt == qh->dev->tt && (!device->tt->multi || device->ttport == qh->dev->ttport)) {
                if(device->speed==USB_SPEED_LOW || qh->dev->speed==USB_SPEED_LOW)return false;
                tt+=qh->tt_ns;++tt_starts;
            }
            for(unsigned micro=0;micro<8;++micro) {
                if(qh->smask&(1u<<micro))usage[micro]+=qh->start_ns;
                if(qh->cmask&(1u<<micro))usage[micro]+=qh->complete_ns;
            }
        }
        uint32_t limit=device->speed==USB_SPEED_LOW ? TT_LOW_WINDOW_NS : TT_WINDOW_NS;
        if(tt>limit || tt_starts>16u)return false;
        for(unsigned micro=0;micro<8;++micro) {
            if(proposed->smask&(1u<<micro))usage[micro]+=proposed->start_ns;
            if(proposed->cmask&(1u<<micro))usage[micro]+=proposed->complete_ns;
            if(usage[micro]>HS_PERIODIC_NS)return false;
        }
    }
    return true;
}

/** @brief Choose a frame/microframe phase without publishing an overbooked QH. */
int ehci_bandwidth_admit(const struct ehci_hcd *controller,
                         const struct usb_device *device, const struct usb_host_endpoint *endpoint,
                         struct ehci_bandwidth *result)
{
    if(!controller || !device || !endpoint || !result || device->speed < USB_SPEED_LOW || device->speed > USB_SPEED_HIGH ||
       !usb_endpoint_xfer_int(&endpoint->desc) || !usb_endpoint_num(&endpoint->desc) ||
       (endpoint->desc.bEndpointAddress&0x70u) || !endpoint->desc.bInterval || !usb_endpoint_maxp(&endpoint->desc))
        return -EINVAL;
    struct ehci_bandwidth proposed={.period=1};
    unsigned microperiod=8;
    if(device->speed==USB_SPEED_HIGH) {
        if(endpoint->desc.bInterval>16 || usb_endpoint_maxp(&endpoint->desc)>1024)return -EOPNOTSUPP;
        microperiod=1u<<(endpoint->desc.bInterval-1u);
        if(microperiod>=8) {
            unsigned frames=microperiod/8;
            proposed.period=frames>EHCI_FRAME_COUNT ? EHCI_FRAME_COUNT : frames;
            microperiod=8;
        }
        proposed.start_ns = hs_ns(usb_endpoint_maxp(&endpoint->desc)) * usb_endpoint_maxp_mult(&endpoint->desc);
    } else {
        if(!(device->tt ? device->tt->hub->devaddr : 0) || !device->ttport ||
           usb_endpoint_maxp(&endpoint->desc)>(device->speed==USB_SPEED_LOW ? 8 : 64))return -EOPNOTSUPP;
        while(proposed.period*2u<=endpoint->desc.bInterval)proposed.period*=2;
        proposed.tt_ns=tt_ns(device->speed,usb_endpoint_maxp(&endpoint->desc));
        if(proposed.tt_ns>(device->speed==USB_SPEED_LOW ? TT_LOW_WINDOW_NS : TT_WINDOW_NS))
            return -EOPNOTSUPP;
        /* A split OUT transfers its payload in SSPLIT, an IN in CSPLIT. */
        bool in = usb_endpoint_dir_in(&endpoint->desc);
        unsigned int bytes = usb_endpoint_maxp(&endpoint->desc);
        proposed.start_ns = hs_ns(0) + hs_ns(in ? 0 : bytes);
        proposed.complete_ns = hs_ns(0) + hs_ns(in ? bytes : 0);
        proposed.smask=1; proposed.cmask=0x1cu;
    }
    for(unsigned phase=0;phase<proposed.period;++phase) {
        proposed.phase=(uint16_t)phase;
        unsigned choices=device->speed==USB_SPEED_HIGH ? microperiod : 1;
        for(unsigned u=0;u<choices;++u) {
            if(device->speed==USB_SPEED_HIGH) {
                proposed.smask=0;
                for(unsigned i=u;i<8;i+=microperiod)proposed.smask|=1u<<i;
            }
            if(fits(controller,device,&proposed)) { *result=proposed;return 0; }
        }
    }
    return -ENOSPC;
}
