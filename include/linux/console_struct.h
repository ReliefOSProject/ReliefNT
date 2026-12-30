/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_CONSOLE_STRUCT_H
#define _LINUX_CONSOLE_STRUCT_H
#include <linux/tty_port.h>
#include <linux/vt.h>
#include <linux/kd.h>

/** @brief One virtual console with its independent TTY and VT controller. */
struct vc_data {
    struct tty_port port;
    unsigned short vc_num;
    unsigned int vc_cols, vc_rows;
    unsigned int vc_size_row, vc_scan_lines, vc_cell_height;
    unsigned short vc_mode;
    unsigned short vc_hi_font_mask;
    struct vt_mode vt_mode;
    struct pid *vt_pid;
    int vt_newvt;
};

struct vc {
    struct vc_data *d;
    struct work_struct SAK_work;
};

extern struct vc vc_cons[MAX_NR_CONSOLES];
extern int fg_console;
extern int last_console;
#endif
