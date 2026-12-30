/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_X86_USER_H
#define RELIEFNT_X86_USER_H

#include <reliefnt/types.h>

struct task_struct;

/* Linux x86-64 user_regs_struct and ELF gregset share this layout. */
struct linux_user_regs {
    uint64_t r15, r14, r13, r12, rbp, rbx;
    uint64_t r11, r10, r9, r8, rax, rcx, rdx, rsi, rdi;
    uint64_t orig_rax, rip, cs, eflags, rsp, ss;
    uint64_t fs_base, gs_base, ds, es, fs, gs;
};

/** @brief Export saved x86-64 registers, including FS/GS bases and the GS selector.
 * @param task Task with a stable saved frame under execution ownership.
 * @param regs Output in the Linux user-area and core-note layout.
 */
void x86_user_regs_export(const struct task_struct *task, struct linux_user_regs *regs);

/** @brief Export a Linux FXSAVE or standard XSAVE user register set.
 * @param task Task with a stable saved FPU image under execution ownership.
 * @param image Buffer sized for the selected register set.
 * @param extended True for XSAVE on a machine with XSAVE enabled.
 */
void x86_user_fpu_export(struct task_struct *task, uint8_t *image, bool extended);

#endif
