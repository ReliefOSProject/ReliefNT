/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_TERMIOS_H
#define RELIEFNT_LINUX_TERMIOS_H

#if !defined(__KERNEL__) && defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <sys/ioctl.h>
#include <asm/termbits.h>
#else
#include <uapi/linux/termios.h>
#endif

#endif
