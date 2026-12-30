/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_KBD_KERN_H
#define _LINUX_KBD_KERN_H
#include <linux/types.h>
#include <linux/vt.h>

struct kbd_struct {
    unsigned char lockstate, slockstate;
    unsigned char ledflagstate:4, default_ledflagstate:4;
    unsigned char kbdmode:3, ledmode:1;
    unsigned char modeflags;
};
#define VC_SCROLLOCK 0
#define VC_NUMLOCK 1
#define VC_CAPSLOCK 2
#define VC_XLATE 0
#define VC_MEDIUMRAW 1
#define VC_RAW 2
#define VC_UNICODE 3
#define VC_OFF 4
#define VC_APPLIC 0
#define VC_CKMODE 1
#define VC_REPEAT 2
#define VC_CRLF 3
#define VC_META 4
#define LED_SHOW_FLAGS 0
#define LED_SHOW_IOCTL 1

extern struct kbd_struct kbd_table[MAX_NR_CONSOLES];
void vt_set_leds_compute_shiftstate(void);
#endif
