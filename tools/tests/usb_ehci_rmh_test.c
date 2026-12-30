/* SPDX-License-Identifier: Apache-2.0 */
/* Model a powered high-speed hub at the EHCI DMA boundary. The device and
 * configuration descriptors are from the 24ae:4824 and 24ae:1423 interfaces.
 * Only standard boot protocol packets are synthesized, never user input. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/console.h>
#include <reliefnt/framebuffer.h>
#include "../../drivers/usb/ehci/internal.h"

static const uint8_t keyboard[]={
    0x12,0x01,0x10,0x01,0x00,0x00,0x00,0x08,0xae,0x24,0x24,0x48,0x02,0x01,0x01,0x02,0x00,0x01,
    0x09,0x02,0x6d,0x00,0x04,0x01,0x00,0xa0,0xfa,
    0x09,0x04,0x00,0x00,0x01,0x03,0x01,0x01,0x00,
    0x09,0x21,0x11,0x01,0x00,0x01,0x22,0x5a,0x00,
    0x07,0x05,0x81,0x03,0x20,0x00,0x01,
    0x09,0x04,0x01,0x00,0x01,0x03,0x00,0x00,0x00,
    0x09,0x21,0x11,0x01,0x00,0x01,0x22,0x49,0x00,
    0x07,0x05,0x82,0x03,0x20,0x00,0x01,
    0x09,0x04,0x02,0x00,0x01,0x03,0x01,0x01,0x00,
    0x09,0x21,0x11,0x01,0x21,0x01,0x22,0x84,0x00,
    0x07,0x05,0x83,0x03,0x20,0x00,0x01,
    0x09,0x04,0x03,0x00,0x01,0x03,0x00,0x00,0x00,
    0x09,0x21,0x11,0x01,0x21,0x01,0x22,0x1f,0x00,
    0x07,0x05,0x84,0x03,0x40,0x00,0x01,
};
static const uint8_t mouse[]={
    0x12,0x01,0x00,0x02,0x00,0x00,0x00,0x40,0xae,0x24,0x23,0x14,0x05,0x01,0x01,0x02,0x03,0x01,
    0x09,0x02,0x5b,0x00,0x03,0x01,0x00,0xa0,0x96,
    0x09,0x04,0x00,0x00,0x01,0x03,0x01,0x02,0x00,
    0x09,0x21,0x11,0x01,0x00,0x01,0x22,0x51,0x00,
    0x07,0x05,0x81,0x03,0x08,0x00,0x01,
    0x09,0x04,0x01,0x00,0x01,0x03,0x01,0x01,0x00,
    0x09,0x21,0x11,0x01,0x00,0x01,0x22,0x28,0x01,
    0x07,0x05,0x82,0x03,0x40,0x00,0x01,
    0x09,0x04,0x02,0x00,0x02,0x03,0x00,0x00,0x00,
    0x09,0x21,0x11,0x01,0x00,0x01,0x22,0x22,0x00,
    0x07,0x05,0x84,0x03,0x00,0x02,0x04,
    0x07,0x05,0x04,0x03,0x00,0x02,0x04,
};

static struct ehci_dma dma;
static struct ehci_controller host={.dma=&dma,.dma_phys=0x400000,.addresses={3}};
static struct ehci_device hub={.usb={.operations=&ehci_device_operations,.host_context=&host,
    .address=1,.speed=USB_SPEED_HIGH,.ep0_max_packet=64,.vendor=0x8087,.product=0x0024}};
static unsigned command,reset_port,boot_interfaces[5],key_events,mouse_events;
static uint16_t ports[]={0,0x100,0x101,0x100,0x501};
static const struct framebuffer fb={.available=true,.width=800,.height=600};

void *kernel_malloc(size_t n){return calloc(1,n);}
void kernel_free(void *p){free(p);}
void console_log(enum console_log_level level,const char *format,...)
{(void)level;(void)format;}
const struct framebuffer *framebuffer_get(void){return &fb;}
void usb_host_request_service(struct usb_host *h){(void)h;abort();}
int usb_storage_probe(struct usb_device *d,uint8_t i,struct usb_endpoint in,
                      struct usb_endpoint out,struct usb_storage **s)
{(void)d;(void)i;(void)in;(void)out;(void)s;abort();}
int usb_storage_disconnect(struct usb_storage *s){(void)s;abort();}
void usb_storage_release(struct usb_storage *s){(void)s;abort();}
void input_handle_scancode(uint8_t key,uint8_t pressed)
{assert(key==0x1c && pressed==(key_events==0));++key_events;}
void input_push_mouse(int32_t x,int32_t y,int32_t dx,int32_t dy,uint8_t buttons)
{
    assert(x==412 && y==295);
    if(!mouse_events)assert(dx==12 && dy==-5 && buttons==1);
    else assert(!dx && !dy && !buttons);
    ++mouse_events;
}
void input_push_mouse_wheel(int32_t x,int32_t y,int32_t wheel,uint8_t buttons)
{(void)x;(void)y;(void)wheel;(void)buttons;abort();}
void ehci_delay(unsigned ms){(void)ms;}
int ehci_timer_start(struct ehci_timer *t){(void)t;return 0;}
bool ehci_timer_expired(struct ehci_timer *t,uint64_t us){(void)t;(void)us;return true;}
int ehci_wait(struct ehci_controller *c,unsigned off,uint32_t mask,uint32_t want,unsigned ms)
{(void)c;(void)off;(void)mask;(void)want;(void)ms;return 0;}
uint32_t ehci_read(struct ehci_controller *c,unsigned off)
{assert(c==&host && off==EHCI_CMD);return command;}

/* Emulate a complete control chain only after the driver publishes it. */
void ehci_write(struct ehci_controller *c,unsigned off,uint32_t value)
{
    assert(c==&host && off==EHCI_CMD);
    command=value;
    if(!(command&EHCI_ASE))return;
    const uint8_t *s=dma.setup;
    unsigned index=s[4],length=s[6]|(unsigned)s[7]<<8;
    unsigned addr=dma.transfer.characteristics&127u;
    unsigned speed=dma.transfer.characteristics>>12&3u;
    unsigned route=dma.transfer.capabilities>>16&0x3fffu;
    if(addr==1) {
        assert(speed==USB_SPEED_HIGH && !route);
        if(s[0]==0xa0) {
            assert(s[1]==6 && s[3]==0x29 && length==7);
            memcpy(dma.data,(uint8_t[]){9,0x29,4,0,0,0,0},7);
        } else {
            assert(index && index<=4);
            if(s[0]==0xa3) {
                assert(!s[1] && length==4);
                memcpy(dma.data,(uint8_t[]){ports[index],ports[index]>>8,0,0},4);
            } else {
                assert(s[0]==0x23 && s[1]==3 && (s[2]==8 || s[2]==4));
                if(s[2]==4){reset_port=index;ports[index]|=2;}
            }
        }
    } else {
        bool full=reset_port==2;
        assert(full || reset_port==4);
        const uint8_t *info=full ? keyboard : mouse;
        if(s[1]==6) {
            assert(s[0]==0x80 && (s[3]==1 || s[3]==2));
            size_t size=full ? sizeof(keyboard) : sizeof(mouse);
            assert(length<=(s[3]==1 ? 18 : size-18));
            memcpy(dma.data,info+(s[3]==1 ? 0 : 18),length);
            if(!addr)fprintf(stderr,"port=%u status=%04x EPS=%u TT=%04x\n",
                             reset_port,ports[reset_port],speed,route);
        } else if(s[0]==0x21) {
            assert((s[1]==11 || s[1]==10) && !s[2] && !s[3] && !length && index<4);
            if(s[1]==11)boot_interfaces[reset_port]|=1u<<index;
        } else assert(!s[0] && (s[1]==5 || s[1]==9) && !length);
        assert(speed==(full ? USB_SPEED_FULL : USB_SPEED_HIGH));
        assert(route==(full ? (1u|(2u<<7)) : 0));
    }
    for(unsigned i=0;i<(length ? 3u : 2u);++i)
        dma.descriptors[i].token&=~(EHCI_TD_ACTIVE|0x7fff0000u);
}

static void complete_report(unsigned slot,const uint8_t *data,unsigned bytes)
{
    struct ehci_qtd *td=&dma.hid_descriptors[slot];
    unsigned packet=host.hid[slot].endpoint.max_packet;
    assert((td->token&EHCI_TD_ACTIVE) && bytes<=packet);
    memcpy(dma.reports[slot],data,bytes);
    td->token=(td->token&~(EHCI_TD_ACTIVE|0x7fff0000u))|((packet-bytes)<<16);
    ehci_hid_poll(&host);
    assert(td->token&EHCI_TD_ACTIVE);
}

int main(void)
{
    host.devices=&hub;
    assert(!ehci_hub_initialize(&host,&hub));
    assert(boot_interfaces[2]&1u);
    assert(boot_interfaces[4]&1u);
    int kb=-1,ptr=-1;
    for(unsigned i=0;i<EHCI_MAX_HID;++i) {
        const struct ehci_hid *hid=&host.hid[i];
        if(!hid->device || hid->interface_number)continue;
        const struct usb_device *dev=&hid->device->usb;
        assert(dev->vendor==0x24ae && hid->endpoint.address==0x81);
        unsigned route=dma.hid_heads[i].capabilities>>16&0x3fffu;
        unsigned speed=dma.hid_heads[i].characteristics>>12&3u;
        if(dev->product==0x4824) {
            assert(speed==USB_SPEED_FULL && route==(1u|(2u<<7)) && hid->cmask);
            assert(hid->protocol==1 && hid->endpoint.max_packet==32);
            kb=i;
        } else {
            assert(dev->product==0x1423 && speed==USB_SPEED_HIGH && !route && !hid->cmask);
            assert(hid->protocol==2 && hid->smask==0xff && hid->endpoint.max_packet==8);
            ptr=i;
        }
    }
    assert(kb>=0 && ptr>=0 && (command&EHCI_PSE));
    complete_report(kb,(uint8_t[]){0,0,0x28,0,0,0,0,0},8);
    complete_report(ptr,(uint8_t[]){1,12,251},3);
    assert(key_events==1 && mouse_events==1);
    ports[2]=ports[4]=0x100;
    ehci_hubs_scan(&host);
    ehci_devices_collect(&host);
    assert(key_events==2 && mouse_events==2 && host.devices==&hub && !(command&EHCI_PSE));
    puts("PASS powered hub: Rapoo FS keyboard via TT, HS mouse direct, boot input and unplug releases");
}
