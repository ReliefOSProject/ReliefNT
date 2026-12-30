/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <reliefnt/console.h>
#include "../../drivers/usb/ehci/internal.h"

static struct ehci_controller controller;
static struct ehci_device hub={.usb={.address=1,.speed=USB_SPEED_HIGH}};
static struct ehci_device children[2];
static struct fixture_port {
    uint16_t status,changes;
    unsigned resets;
    uint8_t expected_speed;
    bool reject_attach,reject_ack;
} ports[2];

void console_log(enum console_log_level level,const char *format,...){(void)level;(void)format;}
void ehci_delay(unsigned ms){(void)ms;}

int ehci_request(struct usb_device *device,uint8_t type,uint8_t request,
                 uint16_t value,uint16_t index,void *data,uint16_t length,uint32_t *actual)
{
    assert(device==&hub.usb);
    *actual=length;
    if(type==0xa0) {
        assert(request==6 && value==0x2900 && !index && length==7);
        __builtin_memcpy(data,(const uint8_t[]){7,0x29,2,0,0,0,0},7);
        return 0;
    }
    assert(index>=1 && index<=2);
    struct fixture_port *port=&ports[index-1];
    if(type==0xa3) {
        assert(!request && !value && length==4);
        uint8_t *reply=data;
        reply[0]=port->status;reply[1]=port->status>>8;
        reply[2]=port->changes;reply[3]=port->changes>>8;
        return 0;
    }
    assert(type==0x23 && !length && !data);
    if(request==3 && value==8)return 0;
    if(request==3 && value==4) {
        assert(port->status&1u);
        port->status|=2u;port->changes|=1u<<4;
        ++port->resets;
        return 0;
    }
    assert(request==1 && value>=16 && value<=20);
    if(value==16 && port->reject_ack)return -EPIPE;
    port->changes&=~(1u<<(value-16));
    return 0;
}

int ehci_device_attach(struct ehci_controller *owner,struct ehci_device *parent,
                       uint8_t port,uint8_t root_port,uint8_t speed)
{
    assert(owner==&controller && parent==&hub && !root_port && port>=1 && port<=2);
    assert(speed==ports[port-1].expected_speed);
    if(ports[port-1].reject_attach)return -EPIPE;
    struct ehci_device *device=&children[port-1];
    if(!device->parent) {
        device->parent=&hub;device->parent_port=port;
        device->next=controller.devices;controller.devices=device;
    }
    device->usb.disconnected=false;
    return 0;
}

void ehci_device_disconnect(struct ehci_controller *owner,struct ehci_device *device)
{
    assert(owner==&controller && device->parent==&hub);
    device->usb.disconnected=true;
}

int main(void)
{
    controller.devices=&hub;
    /* USB 2.0 Table 11-21: both ports powered, FS and HS respectively. */
    ports[0]=(struct fixture_port){.status=0x0101,.changes=1,.expected_speed=USB_SPEED_FULL,.reject_attach=true};
    ports[1]=(struct fixture_port){.status=0x0501,.changes=1,.expected_speed=USB_SPEED_HIGH};
    assert(!ehci_hub_initialize(&controller,&hub));
    assert(ports[0].resets==1 && ports[1].resets==1);
    assert(children[1].parent==&hub && !children[1].usb.disconnected);
    for(unsigned scan=0;scan<20;++scan)ehci_hubs_scan(&controller);
    assert(ports[0].resets==3 && ports[1].resets==1);

    /* A failed connection-change acknowledge must not reopen the retry
     * budget on each scan. The healthy device stays attached. */
    ports[0].changes=1u;ports[0].reject_ack=true;
    for(unsigned scan=0;scan<20;++scan)ehci_hubs_scan(&controller);
    assert(ports[0].resets==3 && !children[1].usb.disconnected);

    /* A new attachment can enumerate even after the previous one exhausted
     * its retries. No reboot and no reset of the other port. */
    ports[0]=(struct fixture_port){.status=0x0301,.changes=1,.expected_speed=USB_SPEED_LOW,.resets=3};
    ehci_hubs_scan(&controller);
    assert(ports[0].resets==4 && children[0].parent==&hub && !children[0].usb.disconnected);
    ehci_hubs_scan(&controller);
    assert(ports[0].resets==4 && ports[1].resets==1 && !children[1].usb.disconnected);
    ports[0].status=0x0701;ports[0].changes=1;
    ehci_hubs_scan(&controller);
    assert(children[0].usb.disconnected && !children[1].usb.disconnected);
    ports[1].status=0x0100;ports[1].changes=1;
    hub.usb.speed=USB_SPEED_FULL;
    ports[0].status=0x0501;ports[0].changes=1;
    ehci_hubs_scan(&controller);
    assert(children[0].usb.disconnected && children[1].usb.disconnected);
    puts("PASS powered USB2 hub port speeds FS/HS/LS and invalid downstream combinations");
    puts("PASS EHCI hub isolates a stalled port, bounds resets, and retries after replacement");
}
