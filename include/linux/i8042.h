/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_I8042_H
#define RELIEFNT_LINUX_I8042_H
#include <linux/types.h>
#define I8042_CMD_CTL_RCTR    0x0120
#define I8042_CMD_CTL_WCTR    0x1060
#define I8042_CMD_KBD_DISABLE 0x00ad
#define I8042_CMD_KBD_ENABLE  0x00ae
#define I8042_CMD_AUX_DISABLE 0x00a7
#define I8042_CMD_AUX_ENABLE  0x00a8
#define I8042_CMD_AUX_SEND    0x10d4
#define I8042_STR_PARITY      0x80
#define I8042_STR_TIMEOUT     0x40
#define I8042_STR_AUXDATA     0x20
#define I8042_STR_IBF         0x02
#define I8042_STR_OBF         0x01
#define I8042_CTR_KBDINT      0x01
#define I8042_CTR_AUXINT      0x02
#define I8042_CTR_KBDDIS      0x10
#define I8042_CTR_AUXDIS      0x20
#define I8042_CTR_XLATE       0x40
int i8042_command(unsigned char *param, int command);
#endif
