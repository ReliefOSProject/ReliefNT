/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/usb/host/xhci.h"

static u32 controller_status;
static unsigned int status_reads;
static unsigned int acknowledgements;
static unsigned int transfers;

u32 xhci_read(struct xhci_hcd *xhci, u32 offset)
{
    assert(offset == xhci->operational + XHCI_STATUS);
    ++status_reads;
    return controller_status;
}

void xhci_write64(struct xhci_hcd *xhci, u32 offset, u64 value)
{
    assert(offset == xhci->runtime + 0x38);
    assert(value == ((xhci->events.physical + sizeof(struct xhci_trb)) | BIT(3)));
    ++acknowledgements;
}

void xhci_handle_transfer(struct xhci_hcd *xhci, const struct xhci_trb *event)
{
    assert(xhci->event_index == 1 && event->lo == 0x100000);
    ++transfers;
}

static void controller_error(void)
{
    const u32 failure_statuses[] = {BIT(2), BIT(12), UINT32_MAX};
    struct xhci_trb ring[XHCI_EVENT_COUNT] = {
        {.lo = 0x100000, .control = (XHCI_EVENT_TRANSFER << 10) | XHCI_TRB_CYCLE},
    };
    struct xhci_hcd controller = {
        .operational = 0x40,
        .runtime = 0x200,
        .events = {.cpu = ring, .physical = 0x200000},
        .event_cycle = 1,
    };
    spin_lock_init(&controller.lock);
    for (size_t i = 0; i < sizeof(failure_statuses) / sizeof(failure_statuses[0]); ++i) {
        controller.stop.failed = false;
        controller_status = failure_statuses[i];
        status_reads = 0;
        xhci_events(&controller);
        assert(controller.stop.failed && status_reads == 1);
        assert(!controller.event_index && !acknowledgements && !transfers);

        controller_status = 0;
        xhci_events(&controller);
        assert(controller.stop.failed && status_reads == 1);
        assert(!controller.event_index && !acknowledgements && !transfers);
    }

    /* Model the cleared failure state after a successful controller restart. */
    controller.stop.failed = false;
    xhci_events(&controller);
    assert(!controller.stop.failed && status_reads == 2);
    assert(controller.event_index == 1 && acknowledgements == 1 && transfers == 1);
}

static void transfer(void)
{
    struct xhci_pending pending={.trbs={0x100000},.trb_lengths={16},.count=1,
        .event_type=XHCI_EVENT_TRANSFER,.slot=4,.endpoint=3};
    struct xhci_trb event={.lo=0x100000,.status=(1u<<24)|4,
        .control=(4u<<24)|(3u<<16)|(32u<<10)|(1u<<1)|(0x7fu<<3)|(7u<<21)};
    assert(xhci_event_match(&pending,&event));
    event.control|=1u<<2;assert(!xhci_event_match(&pending,&event));event.control&=~(1u<<2);
    event.control^=1u<<24;assert(!xhci_event_match(&pending,&event));event.control^=1u<<24;
    event.control^=1u<<16;assert(!xhci_event_match(&pending,&event));event.control^=1u<<16;
    event.control^=1u<<10;assert(!xhci_event_match(&pending,&event));event.control^=1u<<10;
    event.lo=0x100001;assert(!xhci_event_match(&pending,&event));
    event.lo=0x100010;assert(!xhci_event_match(&pending,&event));
    event.lo=0x100000;event.status=(1u<<24)|17;assert(!xhci_event_match(&pending,&event));
    event.status=0;assert(!xhci_event_match(&pending,&event));
}
static void command(void)
{
    struct xhci_pending pending={.trbs={0x100000},.count=1,
        .event_type=XHCI_EVENT_COMMAND,.slot=4};
    struct xhci_trb event={.lo=0x10000f,.status=1u<<24,
        .control=(4u<<24)|(33u<<10)|(0x1ffu<<1)};
    assert(xhci_event_match(&pending,&event));
    event.control|=1u<<16;assert(!xhci_event_match(&pending,&event));event.control&=~(1u<<16);
    event.control^=1u<<24;assert(!xhci_event_match(&pending,&event));event.control^=1u<<24;
    event.control^=1u<<10;assert(!xhci_event_match(&pending,&event));event.control^=1u<<10;
    event.lo=0x10001f;assert(!xhci_event_match(&pending,&event));
}
int main(int argc,char **argv)
{
    assert(argc==2);
    if(!strcmp(argv[1],"transfer"))transfer();
    else if(!strcmp(argv[1],"command"))command();
    else if (!strcmp(argv[1], "controller-error")) controller_error();
    else assert(0);
    puts("USB xHCI event reserved padding case passed");return 0;
}
