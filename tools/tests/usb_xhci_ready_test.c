/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/usb/xhci/internal.h"
/* Keep host sanitizers from retaining the driver's boot registration. */
#undef block_initcall
#define block_initcall(function) \
    static int (*const ignored_initcall)(void) __attribute__((unused)) = function
#undef module_exit
#define module_exit(function) \
    static void (*const ignored_exitcall)(void) __attribute__((unused)) = function
#include "../../drivers/usb/xhci/controller.c"

static uint32_t registers[64];
static struct xhci_controller controller;
static uint16_t pci_command;
static unsigned timer_checks, command_reads, command_writes, unregisters;
static bool ready_timeout;

int xhci_timer_start(struct xhci_timer *timer)
{
    *timer = (struct xhci_timer){0};
    return 0;
}

bool xhci_timer_expired(struct xhci_timer *timer, uint64_t microseconds)
{
    (void)timer;
    assert(microseconds == 1000000u);
    assert(controller.stop.failed);
    /* Operational registers must remain untouched while CNR is set. */
    assert(registers[(controller.operational + XHCI_CMD) / 4u] == 1u);
    assert(!command_reads && !command_writes && !unregisters);
    ++timer_checks;
    if (!ready_timeout && timer_checks == 2u)
        registers[(controller.operational + XHCI_STATUS) / 4u] = XHCI_HALTED;
    return ready_timeout && timer_checks == 3u;
}

uint16_t pci_config_read16(uint8_t bus, uint8_t slot, uint8_t function, uint8_t offset)
{
    assert(bus == 0 && slot == 20 && function == 0 && offset == 4);
    assert(!(registers[(controller.operational + XHCI_STATUS) / 4u] & XHCI_CNR));
    assert(!registers[(controller.operational + XHCI_CMD) / 4u]);
    ++command_reads;
    return pci_command;
}

void pci_config_write16(uint8_t bus, uint8_t slot, uint8_t function,
                        uint8_t offset, uint16_t value)
{
    assert(bus == 0 && slot == 20 && function == 0 && offset == 4);
    assert(value == 2u && command_reads == 1u);
    pci_command = value;
    ++command_writes;
}

int usb_host_unregister(struct usb_host *host)
{
    assert(host == (struct usb_host *)&controller);
    assert(!(registers[(controller.operational + XHCI_STATUS) / 4u] & XHCI_CNR));
    ++unregisters;
    return 0;
}

static void setup(void)
{
    memset(registers, 0, sizeof(registers));
    controller = (struct xhci_controller){
        .pci = {.slot = 20},
        .mapping = (volatile uint8_t *)registers,
        .mapping_bytes = sizeof(registers),
        .operational = 0x40,
        .owned = true,
        .dcbaa = {.physical = 0x123000, .pages = 1},
        .stop = {.registered = true},
        .host = (struct usb_host *)&controller,
    };
    registers[(controller.operational + XHCI_CMD) / 4u] = 1u;
    registers[(controller.operational + XHCI_STATUS) / 4u] = XHCI_CNR | XHCI_HALTED;
    pci_command = 6u;
    timer_checks = command_reads = command_writes = unregisters = 0;
    ready_timeout = false;
}

int main(void)
{
    setup();
    assert(!controller_stop(&controller));
    assert(timer_checks == 2u && command_reads == 2u && command_writes == 1u);
    assert(unregisters == 1u && !controller.host && !controller.stop.registered);
    assert(controller.stop.stopped && controller.stop.failed && pci_command == 2u);

    setup();
    ready_timeout = true;
    assert(controller_stop(&controller) == -ETIMEDOUT);
    assert(timer_checks == 3u && !command_reads && !command_writes && !unregisters);
    assert(controller.stop.failed && !controller.stop.stopped && controller.stop.registered);
    assert(controller.host == (struct usb_host *)&controller && pci_command == 6u);
    assert(controller.dcbaa.physical == 0x123000 && controller.dcbaa.pages == 1u);
    assert(controller.mapping == (volatile uint8_t *)registers);
    assert(registers[(controller.operational + XHCI_CMD) / 4u] == 1u);

    /* A later teardown can retry after hardware becomes ready. */
    ready_timeout = false;
    registers[(controller.operational + XHCI_STATUS) / 4u] = XHCI_HALTED;
    assert(!controller_stop(&controller));
    assert(command_reads == 2u && command_writes == 1u && unregisters == 1u);
    assert(controller.stop.stopped && !controller.stop.registered);

    setup();
    controller.stop.stopped = true;
    controller.mapping = NULL;
    assert(!controller_stop(&controller));
    assert(!timer_checks && !command_reads && !command_writes && !unregisters);

    setup();
    controller.owned = false;
    controller.mapping = NULL;
    assert(!controller_stop(&controller) && controller.stop.stopped);
    assert(!timer_checks && !command_reads && !command_writes && !unregisters);
    puts("USB xHCI waits for CNR before operational register writes");
}
