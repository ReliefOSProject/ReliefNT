/* SPDX-License-Identifier: Apache-2.0 */
#include "ehci.h"

/** @brief Insert a periodic queue head in descending interval order.
 * Admission reserves bandwidth on each frame and transaction translator
 * that the endpoint can use. The caller holds the host schedule lock.
 */
int ehci_qh_schedule(struct ehci_hcd *ehci, struct ehci_qh *qh)
{
    struct ehci_bandwidth bw;
    int rc = ehci_bandwidth_admit(ehci, qh->dev, qh->ep, &bw);
    if (rc) return rc;
    qh->period = bw.period;
    qh->phase = bw.phase;
    qh->smask = bw.smask;
    qh->cmask = bw.cmask;
    qh->start_ns = bw.start_ns;
    qh->complete_ns = bw.complete_ns;
    qh->tt_ns = bw.tt_ns;
    struct ehci_qh *next;
    list_for_each_entry(next, &ehci->intr_qh_list, node) {
        if (next->period >= qh->period) continue;
        list_add_tail(&qh->node, &next->node);
        return 0;
    }
    list_add_tail(&qh->node, &ehci->intr_qh_list);
    return 0;
}

/* Periods are powers of two. All frames that visit a queue share its
 * successor, the first active queue with a compatible shorter phase. */
int ehci_periodic_rebuild(struct ehci_hcd *ehci)
{
    bool active = false;
    struct ehci_qh *qh;
    for (unsigned int i = 0; i < EHCI_FRAME_COUNT; ++i)
        ehci->dma->frames[i] = EHCI_TERMINATE;
    for (struct list_head *node = ehci->intr_qh_list.prev; node != &ehci->intr_qh_list;
         node = node->prev) {
        qh = list_entry(node, struct ehci_qh, node);
        if (!qh->urb) continue;
        qh->hw->link = ehci->dma->frames[qh->phase];
        for (unsigned int i = qh->phase; i < EHCI_FRAME_COUNT; i += qh->period)
            ehci->dma->frames[i] = qh->qh_dma | EHCI_LINK_QH;
        active = true;
    }
    dma_wmb();
    return active ? ehci_schedule_enable(ehci, true, true) : 0;
}
