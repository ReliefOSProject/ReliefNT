/* SPDX-License-Identifier: Apache-2.0 */
#include "xhci.h"

/* A control data stage and status stage are separate TDs: an IN short
 * establishes the byte count, but only the status event retires the request. */
bool xhci_complete_event(struct xhci_completion *completion, const struct xhci_trb *event)
{
    if (!completion || completion->done || !xhci_event_match(&completion->pending,event)) return false;
    struct xhci_pending *pending=&completion->pending;
    u64 address=event->lo|((u64)event->hi<<32);
    unsigned index=0;
    while (index<pending->count && pending->trbs[index]!=address) ++index;
    unsigned code=event->status>>24;
    u32 residual=event->status&0xffffffu;
    if (code==13) {
        if (!completion->input || (completion->control && (pending->count!=3 || index!=1))) return false;
        u64 actual=0;
        if (!completion->control)
            for (unsigned i=0;i<index;++i) actual+=pending->trb_lengths[i];
        actual+=pending->trb_lengths[index]-residual;
        if (actual>pending->length) return false;
        completion->actual=(u32)actual;
        completion->short_seen=true;
        if (!completion->control) completion->done=true;
    } else if (code==1) {
        if (index!=pending->count-1u || residual) return false;
        if (!completion->short_seen) completion->actual=pending->length;
        completion->done=true;
    } else {
        switch (code) {
        case 3: completion->result = -EOVERFLOW; break;
        case 4:
        case 5: completion->result = -EPROTO; break;
        case 6: completion->result = -EPIPE; break;
        case 23: completion->result = -ETIME; break;
        default: completion->result = -EIO; break;
        }
        completion->done=true;completion->recovery=true;
    }
    return true;
}
