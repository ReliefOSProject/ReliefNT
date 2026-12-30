/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_SPECIAL_INSNS_H
#define RELIEFNT_ASM_SPECIAL_INSNS_H
static inline void clflush(const void *addr)
{
    __asm__ volatile("clflush (%0)" :: "r"(addr) : "memory");
}
static inline void clflushopt(const void *addr)
{
    __asm__ volatile("clflushopt (%0)" :: "r"(addr) : "memory");
}
#endif
