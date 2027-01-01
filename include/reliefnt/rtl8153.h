/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_RTL8153_H
#define RELIEFNT_RTL8153_H

#include <reliefnt/usb_descriptor.h>

#define RTL8153_RX_BYTES (16u * 1024u)
#define RTL8153_TX_BYTES (16u * 1024u)

struct rtl8153;
struct usb_host;

/** @brief Match known USB identities before selecting a vendor configuration. */
bool rtl8153_usb_id(const struct usb_device *usb);
/** @brief Recognize a vendor interface with bulk IN and OUT and optional status IN. */
bool rtl8153_interface(const struct usb_device *usb, const struct usb_config_interface *interface);
/** @brief Initialize and publish a NIC under the retained USB host's transaction gate. */
int rtl8153_attach(struct usb_device *usb, struct usb_host *host, void (*delay_ms)(unsigned),
                   struct rtl8153 **out);
/** @brief Unpublish after callbacks drain, retaining context until the host releases it. */
int rtl8153_detach(struct rtl8153 *nic);
/** @brief Free a detached NIC after the host proves its DMA buffers can be released. */
void rtl8153_release(struct rtl8153 *nic);
/** @brief Sample media status outside network execution, under the host gate. */
bool rtl8153_link_poll(struct rtl8153 *nic, uint64_t now);
/** @brief Consume an RX completion in host task context. */
void rtl8153_receive(struct rtl8153 *nic, const uint8_t *data, uint32_t bytes);
/** @brief Fill a USB TX aggregate in host task context, returning its byte count. */
uint32_t rtl8153_transmit(struct rtl8153 *nic, uint8_t *data, uint32_t capacity);

#endif
