/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_X86_REBOOT_H
#define _ASM_X86_REBOOT_H
struct pt_regs;
struct machine_ops {
    void (*restart)(char *cmd);
    void (*halt)(void);
    void (*power_off)(void);
    void (*shutdown)(void);
    void (*crash_shutdown)(struct pt_regs *regs);
    void (*emergency_restart)(void);
};
extern struct machine_ops machine_ops;
void native_machine_shutdown(void);
void stop_this_cpu(void *unused) __attribute__((noreturn));
#endif
