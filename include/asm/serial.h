/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_SERIAL_H
#define _ASM_X86_SERIAL_H

#define EARLYCON_DEFAULT "uart8250,io,0x3f8,115200n8"
#define BASE_BAUD (1843200 / 16)
#define SERIAL_PORT_DFNS \
    { .iobase = 0x3f8, .irq = 4, .uartclk = BASE_BAUD * 16, .flags = UPF_BOOT_AUTOCONF }, \
    { .iobase = 0x2f8, .irq = 3, .uartclk = BASE_BAUD * 16, .flags = UPF_BOOT_AUTOCONF }, \
    { .iobase = 0x3e8, .irq = 4, .uartclk = BASE_BAUD * 16, .flags = UPF_BOOT_AUTOCONF }, \
    { .iobase = 0x2e8, .irq = 3, .uartclk = BASE_BAUD * 16, .flags = UPF_BOOT_AUTOCONF }
#endif
