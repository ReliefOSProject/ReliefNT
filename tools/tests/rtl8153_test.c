/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/net/rtl8153/internal.h"

struct adapter {
    uint8_t pla[65536], usb[65536];
    unsigned requests, writes, delays;
    bool short_io;
};

static struct adapter hardware;
static const uint8_t factory_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

static int transfer(struct usb_device *device, const uint8_t *setup, void *data,
                    uint16_t length, uint32_t *actual)
{
    struct adapter *adapter = device->host_context;
    uint16_t address = setup[2] | (uint16_t)setup[3] << 8;
    uint16_t index = setup[4] | (uint16_t)setup[5] << 8;
    uint8_t *bank = index & 0x100 ? adapter->pla : adapter->usb;
    assert(setup[1] == 5 && setup[6] == length && !setup[7]);
    assert(!(index & ~0x1ff) && !(address & 3) && address + length <= 65536);
    assert(length == 4 || length == 8);
    ++adapter->requests;
    *actual = adapter->short_io ? length - 1u : length;
    if (setup[0] == 0xc0) {
        memcpy(data, bank + address, *actual);
    } else {
        assert(setup[0] == 0x40 && length == 4);
        unsigned lanes = index & 0x0f;
        assert(lanes && lanes == ((index >> 4) & 0x0f));
        for (unsigned i = 0; i < 4; ++i)
            if (lanes & (1u << i)) bank[address + i] = ((const uint8_t *)data)[i];
        if (bank == adapter->pla && address == 0xe810 && (lanes & 8u))
            bank[0xe813] &= (uint8_t)~0x10;
        ++adapter->writes;
    }
    return 0;
}

static void delay(unsigned milliseconds)
{
    assert(milliseconds == 2);
    ++hardware.delays;
}

static void check_registers(void)
{
    static const struct usb_device_operations ops = {.control=transfer};
    struct usb_device usb = {.operations=&ops, .host_context=&hardware, .speed=USB_SPEED_SUPER};
    uint16_t revision, status;
    uint8_t mac[6];
    const uint16_t revisions[] = {0x5c00, 0x5c10, 0x5c20, 0x5c30, 0x6000, 0x6010};
    for (unsigned i = 0; i < sizeof(revisions) / sizeof(revisions[0]); ++i) {
        uint16_t chip = revisions[i];
        memset(&hardware, 0, sizeof(hardware));
        hardware.pla[0xe612] = (uint8_t)chip;
        hardware.pla[0xe613] = chip >> 8;
        hardware.pla[0xe004] = 2;
        hardware.pla[0xb420] = 3;
        hardware.pla[0xe84f] = 0x82;
        hardware.pla[0xc0a6] = 0xa5;
        hardware.usb[0xd406] = 0x98;
        hardware.usb[0xd80a] = 0x39;
        memcpy(hardware.pla + (i == 0 ? 0xc000 : 0xd000), factory_mac, sizeof(factory_mac));
        assert(!rtl8153_start(&usb, delay, mac, &revision) && revision == chip);
        assert(!memcmp(mac, factory_mac, sizeof(mac)));
        assert(!memcmp(hardware.pla + 0xc000, factory_mac, sizeof(mac)));
        assert(hardware.pla[0xe81c] == 0 && hardware.pla[0xe813] == 0x0c);
        assert(hardware.pla[0xc0a6] == 0xa5 && hardware.pla[0xc010] == 0x0e);
        assert(hardware.pla[0xb401] == 0x12 && hardware.pla[0xb409] == 1);
        assert(hardware.usb[0xd406] == 0 && hardware.usb[0xd40c] == (chip >= 0x6000));

        hardware.pla[0xe908] = RTL8153_LINK_UP | RTL8153_SPEED_100;
        assert(!rtl8153_read_link(&usb, 0, &status) && status == 0x0a);
        assert((hardware.pla[0xe613] & 3) == 2);
        hardware.pla[0xe908] = RTL8153_LINK_UP | RTL8153_SPEED_1000 | RTL8153_FULL_DUPLEX;
        assert(!rtl8153_read_link(&usb, status, &status) && status == 0x13);
        assert((hardware.pla[0xe613] & 3) == 3);
        hardware.pla[0xe908] = 0;
        assert(!rtl8153_read_link(&usb, status, &status) && !status);
    }
    memset(&hardware, 0, sizeof(hardware));
    assert(rtl8153_start(&usb, delay, mac, &revision) == -EOPNOTSUPP && !hardware.writes);
    hardware.short_io = true;
    assert(rtl8153_start(&usb, delay, mac, &revision) == -EPROTO && !hardware.writes);
    hardware.short_io = false;
    hardware.pla[0xe613] = 0x5c;
    assert(rtl8153_start(&usb, delay, mac, &revision) == -ETIMEDOUT);
    assert(hardware.delays == 100 && !hardware.writes);
}

static void check_aggregates(void)
{
    uint8_t output[256], frame[61];
    memset(output, 0xa5, sizeof(output));
    memset(frame, 0x7b, sizeof(frame));
    uint32_t end = rtl8153_tx_append(output, sizeof(output), 0, frame, sizeof(frame));
    assert(end == 69 && !memcmp(output, "\x3d\0\0\xc0\0\0\0\0", 8));
    assert(!memcmp(output + 8, frame, sizeof(frame)));
    assert(!rtl8153_tx_append(output, 139, end, frame, 14));
    assert(rtl8153_tx_append(output, sizeof(output), end, frame, 14) == 140);
    assert(!memcmp(output + 69, "\0\0\0\x3c\0\0\xc0\0\0\0\0", 11));
    assert(!memcmp(output + 80, frame, 14) && output[140] == 0xa5);
    for (unsigned offset = 94; offset < 140; ++offset) assert(output[offset] == 0);
    assert(!rtl8153_tx_append(output, sizeof(output), 0, frame, 13));

    uint8_t input[179] = {[0]=65, [24]=0x22, [96]=59 + 8, [120]=0x44};
    uint32_t cursor = 0, length = 0;
    const uint8_t *packet;
    assert(rtl8153_rx_next(input, sizeof(input), &cursor, &packet, &length) == 1);
    assert(cursor == 96 && packet == input + 24 && *packet == 0x22 && length == 61);
    assert(rtl8153_rx_next(input, sizeof(input), &cursor, &packet, &length) == -EBADMSG);
    input[96] = 59;
    assert(rtl8153_rx_next(input, sizeof(input), &cursor, &packet, &length) == -EBADMSG);
    input[96] = 64;
    assert(rtl8153_rx_next(input, sizeof(input), &cursor, &packet, &length) == -EBADMSG);
    uint8_t complete[184] = {[0]=65, [24]=0x22, [96]=64, [120]=0x44};
    assert(rtl8153_rx_next(complete, sizeof(complete), &cursor, &packet, &length) == 1);
    assert(cursor == sizeof(complete) && packet == complete + 120 && *packet == 0x44 && length == 60);
    assert(!rtl8153_rx_next(complete, sizeof(complete), &cursor, &packet, &length));
    cursor = 0;
    complete[1] = 0x40;
    assert(rtl8153_rx_next(complete, sizeof(complete), &cursor, &packet, &length) == -EBADMSG);
}

int main(void)
{
    check_registers();
    check_aggregates();
    puts("PASS RTL8153 A/B register initialization, media transitions and Ethernet aggregates");
    return 0;
}
