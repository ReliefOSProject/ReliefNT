/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

#define RX_DESCRIPTOR 24u
#define TX_DESCRIPTOR 8u
#define ETH_FCS 4u
#define ETH_MIN_NO_FCS 60u

int rtl8153_rx_next(const uint8_t *data, uint32_t bytes, uint32_t *cursor,
                    const uint8_t **frame, uint32_t *length)
{
    if (*cursor == bytes) return 0;
    if (*cursor > bytes || bytes - *cursor < RX_DESCRIPTOR) return -EBADMSG;
    const uint8_t *desc = data + *cursor;
    uint32_t wire = desc[0] | (uint32_t)(desc[1] & 0x7f) << 8;
    uint32_t available = bytes - *cursor - RX_DESCRIPTOR;
    if (wire < ETH_MIN_NO_FCS + ETH_FCS || wire > RTL8153_ETH_MAX + ETH_FCS ||
        wire > available)
        return -EBADMSG;
    uint32_t end = *cursor + RX_DESCRIPTOR + wire;
    uint32_t padding = (8u - (end & 7u)) & 7u;
    *cursor = padding < bytes - end ? end + padding : bytes;
    *frame = desc + RX_DESCRIPTOR;
    *length = wire - ETH_FCS;
    return 1;
}

uint32_t rtl8153_tx_append(uint8_t *data, uint32_t bytes, uint32_t cursor,
                           const uint8_t *frame, uint32_t length)
{
    if (length < RTL8153_ETH_MIN || length > RTL8153_ETH_MAX || cursor > bytes)
        return 0;
    uint32_t padding = (4u - (cursor & 3u)) & 3u;
    uint32_t wire = length < ETH_MIN_NO_FCS ? ETH_MIN_NO_FCS : length;
    if (bytes - cursor < padding + TX_DESCRIPTOR + wire) return 0;
    __builtin_memset(data + cursor, 0, padding);
    uint8_t *desc = data + cursor + padding;
    __builtin_memset(desc, 0, TX_DESCRIPTOR);
    desc[0] = (uint8_t)wire;
    desc[1] = (uint8_t)(wire >> 8);
    desc[3] = 0xc0; /* First and last descriptor for an ordinary Ethernet frame. */
    __builtin_memcpy(desc + TX_DESCRIPTOR, frame, length);
    __builtin_memset(desc + TX_DESCRIPTOR + length, 0, wire - length);
    return cursor + padding + TX_DESCRIPTOR + wire;
}
