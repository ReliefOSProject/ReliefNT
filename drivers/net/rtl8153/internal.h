/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_RTL8153_INTERNAL_H
#define RELIEFNT_RTL8153_INTERNAL_H

#include <reliefnt/rtl8153.h>
#include <linux/errno.h>

#define RTL8153_ETH_MIN 14u
#define RTL8153_ETH_MAX 1522u

enum rtl8153_media_status {
    RTL8153_FULL_DUPLEX = 1u,
    RTL8153_LINK_UP = 2u,
    RTL8153_SPEED_10 = 4u,
    RTL8153_SPEED_100 = 8u,
    RTL8153_SPEED_1000 = 16u,
};

int rtl8153_start(struct usb_device *usb, void (*delay_ms)(unsigned),
                  uint8_t mac[6], uint16_t *revision);
int rtl8153_read_link(struct usb_device *usb, uint16_t previous, uint16_t *status);

/* Advance one aligned RX record. Return 1, 0 at end, or negative errno. */
int rtl8153_rx_next(const uint8_t *data, uint32_t bytes, uint32_t *cursor,
                    const uint8_t **frame, uint32_t *length);
/* Append one frame to a TX aggregate, padding to Ethernet's minimum size. */
uint32_t rtl8153_tx_append(uint8_t *data, uint32_t bytes, uint32_t cursor,
                           const uint8_t *frame, uint32_t length);

#endif
