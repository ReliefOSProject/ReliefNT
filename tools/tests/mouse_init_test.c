/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <linux/array_size.h>
#include "../../drivers/input/mouse/psmouse-base.c"
#include "../../drivers/input/mouse/vmmouse.c"

struct recorded_event {
    struct input_dev *device;
    unsigned int type, code;
    int value;
};

static struct recorded_event events[16];
static size_t event_count;
static size_t vmware_packets_read;

void input_event(struct input_dev *device, unsigned int type, unsigned int code, int value)
{
    assert(event_count < ARRAY_SIZE(events));
    events[event_count++] = (struct recorded_event){device, type, code, value};
    if (type == EV_KEY) {
        if (value) set_bit(code, device->key);
        else clear_bit(code, device->key);
    }
}

unsigned long vmware_hypercall_slow(unsigned long command, unsigned long in1, unsigned long in3,
                                    unsigned long in4, unsigned long in5, u32 *out1,
                                    u32 *out2, u32 *out3, u32 *out4, u32 *out5)
{
    assert(!in3 && !in4 && !in5 && !out4 && !out5);
    if (command == VMWARE_CMD_ABSPOINTER_STATUS) {
        assert(!in1 && !out1 && !out2 && !out3);
        return vmware_packets_read < 2 ? 4 : 0;
    }
    assert(command == VMWARE_CMD_ABSPOINTER_DATA && in1 == 4 && out1 && out2 && out3);
    assert(vmware_packets_read < 2);
    if (vmware_packets_read++ == 0) {
        *out1 = 65535;
        *out2 = 32768;
        *out3 = 0xff;
        return VMMOUSE_LEFT_BUTTON;
    }
    *out1 = 25;
    *out2 = 12;
    *out3 = 3;
    return VMMOUSE_RELATIVE_PACKET;
}

static void expect_event(size_t index, struct input_dev *dev,
                         unsigned int type, unsigned int code, int value)
{
    assert(index < event_count && events[index].device == dev);
    assert(events[index].type == type && events[index].code == code && events[index].value == value);
}

int main(void)
{
    struct input_dev relative = {.id.product = PSMOUSE_IMEX};
    struct psmouse mouse = {.dev = &relative, .pktsize = 4,
                            .protocol_handler = psmouse_process_byte};
    const u8 explorer_packet[] = {0x18, 56, 200, 1};
    const u8 reverse_packet[] = {0x08, 0, 0, 0x0f};
    const u8 intellimouse_packet[] = {0x08, 0, 0, 0xff};

    for (size_t i = 0; i < ARRAY_SIZE(explorer_packet) - 1; ++i)
        psmouse_receive_byte(&mouse.ps2dev, explorer_packet[i]);
    assert(!event_count);
    psmouse_receive_byte(&mouse.ps2dev, explorer_packet[3]);
    assert(event_count == 9 && !mouse.pktcnt);
    expect_event(0, &relative, EV_REL, REL_WHEEL, -1);
    expect_event(6, &relative, EV_REL, REL_X, -200);
    expect_event(7, &relative, EV_REL, REL_Y, -200);
    expect_event(8, &relative, EV_SYN, SYN_REPORT, 0);

    event_count = 0;
    for (size_t i = 0; i < ARRAY_SIZE(reverse_packet); ++i)
        psmouse_receive_byte(&mouse.ps2dev, reverse_packet[i]);
    expect_event(0, &relative, EV_REL, REL_WHEEL, 1);
    event_count = 0;
    relative.id.product = PSMOUSE_IMPS;
    for (size_t i = 0; i < ARRAY_SIZE(intellimouse_packet); ++i)
        psmouse_receive_byte(&mouse.ps2dev, intellimouse_packet[i]);
    expect_event(0, &relative, EV_REL, REL_WHEEL, 1);

    struct input_dev absolute = {0};
    struct vmmouse_data vmware = {.abs_dev = &absolute};
    mouse.private = &vmware;
    event_count = 0;
    assert(vmmouse_process_byte(&mouse) == PSMOUSE_FULL_PACKET);
    assert(event_count == 16);
    expect_event(0, &absolute, EV_ABS, ABS_X, 65535);
    expect_event(1, &absolute, EV_ABS, ABS_Y, 32768);
    expect_event(2, &relative, EV_REL, REL_WHEEL, 1);
    expect_event(3, &absolute, EV_KEY, BTN_LEFT, 1);
    expect_event(8, &relative, EV_REL, REL_X, 25);
    expect_event(9, &relative, EV_REL, REL_Y, -12);
    expect_event(10, &relative, EV_REL, REL_WHEEL, -3);
    expect_event(11, &absolute, EV_KEY, BTN_LEFT, 0);
    puts("PS/2 and VMware mouse motion, wheel signs and device routing passed");
    return 0;
}
