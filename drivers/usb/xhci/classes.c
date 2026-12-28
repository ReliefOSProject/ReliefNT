/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

int xhci_ep0_packet(uint8_t speed,uint8_t value,uint16_t *packet)
{
    if(!packet || speed>USB_SPEED_SUPER_PLUS)return -EINVAL;
    if(speed>=USB_SPEED_SUPER) {
        if(value!=9)return -EPROTO;
        *packet=512;return 0;
    }
    if((speed==USB_SPEED_LOW && value!=8) || (speed==USB_SPEED_HIGH && value!=64) ||
       (value!=8 && value!=16 && value!=32 && value!=64))return -EPROTO;
    *packet=value;return 0;
}

/** @brief Classify alternate-zero BOT, boot input and Hub interrupt interfaces. */
int xhci_classify_interface(const struct usb_config_interface *interface)
{
    if(!interface)return -EINVAL;
    if(interface->class_code==9) {
        if(!interface->unsupported_endpoint && !interface->subclass && interface->protocol<=3 &&
           interface->endpoint_count==1 && (interface->interrupt.address&0x80u) &&
           interface->interrupt.max_packet && !interface->in.address && !interface->out.address)return 4;
        return -EOPNOTSUPP;
    }
    if(interface->unsupported_endpoint)return 0;
    if(interface->class_code==8 && interface->subclass==6 && interface->protocol==0x50 &&
       interface->endpoint_count==2 && interface->in.address && interface->out.address &&
       !interface->interrupt.address)return 1;
    if(interface->class_code==7 && interface->subclass==1 &&
       (interface->protocol==1 || interface->protocol==2) && interface->out.address &&
       !(interface->out.address&0x80u) && interface->out.max_packet &&
       (!interface->interrupt.address ||
        ((interface->interrupt.address&0x80u) && interface->interrupt.max_packet))) {
        unsigned expected_endpoints = interface->protocol == 1 ? 1u : 2u;
        if(interface->interrupt.address)++expected_endpoints;
        if(interface->endpoint_count==expected_endpoints && interface->protocol==1 &&
           !interface->in.address)
            return 5;
        if(interface->endpoint_count==expected_endpoints && interface->protocol==2 &&
           interface->in.address &&
           (interface->in.address&0x80u) && interface->in.max_packet)
            return 5;
    }
    if(interface->class_code==3 && interface->endpoint_count==1 &&
       interface->interrupt.address && !interface->in.address && !interface->out.address) {
        if(interface->subclass==1 && interface->protocol==1 && interface->interrupt.max_packet>=8)return 2;
        if(interface->subclass==1 && interface->protocol==2 && interface->interrupt.max_packet>=3)return 3;
        if(!interface->subclass && !interface->protocol && interface->hid_report_size)return 3;
    }
    return 0;
}
