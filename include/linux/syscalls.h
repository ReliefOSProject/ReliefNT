/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SYSCALLS_H
#define _LINUX_SYSCALLS_H
#include <linux/types.h>
long sys_reboot(int magic1, int magic2, unsigned int cmd, void __user *arg);
#endif
