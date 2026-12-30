/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _PSMOUSE_H
#define _PSMOUSE_H
#include <linux/input.h>
#include <linux/libps2.h>

#define PSMOUSE_CMD_SETSCALE11 0x00e6
#define PSMOUSE_CMD_SETRES     0x10e8
#define PSMOUSE_CMD_GETID      0x02f2
#define PSMOUSE_CMD_SETRATE    0x10f3
#define PSMOUSE_CMD_ENABLE     0x00f4
#define PSMOUSE_CMD_DISABLE    0x00f5
#define PSMOUSE_CMD_RESET_DIS  0x00f6

typedef enum {
    PSMOUSE_BAD_DATA, PSMOUSE_GOOD_DATA, PSMOUSE_FULL_PACKET
} psmouse_ret_t;

enum psmouse_type {
    PSMOUSE_NONE, PSMOUSE_PS2, PSMOUSE_PS2PP, PSMOUSE_THINKPS, PSMOUSE_GENPS,
    PSMOUSE_IMPS, PSMOUSE_IMEX, PSMOUSE_SYNAPTICS, PSMOUSE_ALPS, PSMOUSE_LIFEBOOK,
    PSMOUSE_TRACKPOINT, PSMOUSE_TOUCHKIT_PS2, PSMOUSE_CORTRON, PSMOUSE_HGPK,
    PSMOUSE_ELANTECH, PSMOUSE_FSP, PSMOUSE_SYNAPTICS_RELATIVE, PSMOUSE_CYPRESS,
    PSMOUSE_FOCALTECH, PSMOUSE_VMMOUSE, PSMOUSE_BYD, PSMOUSE_SYNAPTICS_SMBUS,
    PSMOUSE_ELANTECH_SMBUS, PSMOUSE_AUTO
};

struct psmouse {
    void *private;
    struct input_dev *dev;
    struct ps2dev ps2dev;
    u8 packet[8], badbyte, pktcnt, pktsize;
    unsigned int model;
    char devname[64], phys[48];
    psmouse_ret_t (*protocol_handler)(struct psmouse *);
    void (*disconnect)(struct psmouse *);
};

void psmouse_report_standard_buttons(struct input_dev *dev, u8 buttons);
void psmouse_report_standard_motion(struct input_dev *dev, u8 *packet);
void psmouse_report_standard_packet(struct input_dev *dev, u8 *packet);
#endif
