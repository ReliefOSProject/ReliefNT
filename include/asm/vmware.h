/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_VMWARE_H
#define RELIEFNT_ASM_VMWARE_H
#include <linux/types.h>

#define VMWARE_HYPERVISOR_MAGIC 0x564d5868U
#define VMWARE_HYPERVISOR_PORT  0x5658U
#define VMWARE_HYPERVISOR_HB    1U
#define VMWARE_HYPERVISOR_OUT   2U
#define VMWARE_CMD_GETVERSION   10U
#define CPUID_VMWARE_FEATURES_ECX_VMMCALL 1U
#define CPUID_VMWARE_FEATURES_ECX_VMCALL  2U

unsigned long vmware_hypercall_slow(unsigned long cmd, unsigned long in1, unsigned long in3,
                                    unsigned long in4, unsigned long in5, u32 *out1,
                                    u32 *out2, u32 *out3, u32 *out4, u32 *out5);
static inline unsigned long vmware_hypercall1(unsigned long cmd, unsigned long in1)
{
    return vmware_hypercall_slow(cmd, in1, 0, 0, 0, NULL, NULL, NULL, NULL, NULL);
}
static inline unsigned long vmware_hypercall3(unsigned long cmd, unsigned long in1,
                                              u32 *out1, u32 *out2)
{
    return vmware_hypercall_slow(cmd, in1, 0, 0, 0, out1, out2, NULL, NULL, NULL);
}
static inline unsigned long vmware_hypercall4(unsigned long cmd, unsigned long in1,
                                              u32 *out1, u32 *out2, u32 *out3)
{
    return vmware_hypercall_slow(cmd, in1, 0, 0, 0, out1, out2, out3, NULL, NULL);
}
static inline unsigned long vmware_hypercall5(unsigned long cmd, unsigned long in1,
                                              unsigned long in3, unsigned long in4,
                                              unsigned long in5, u32 *out2)
{
    return vmware_hypercall_slow(cmd, in1, in3, in4, in5, NULL, out2, NULL, NULL, NULL);
}
static inline unsigned long vmware_hypercall6(unsigned long cmd, unsigned long in1,
                                              unsigned long in3, u32 *out2, u32 *out3,
                                              u32 *out4, u32 *out5)
{
    return vmware_hypercall_slow(cmd, in1, in3, 0, 0, NULL, out2, out3, out4, out5);
}
static inline unsigned long vmware_hypercall7(unsigned long cmd, unsigned long in1,
                                              unsigned long in3, unsigned long in4,
                                              unsigned long in5, u32 *out1, u32 *out2, u32 *out3)
{
    return vmware_hypercall_slow(cmd, in1, in3, in4, in5, out1, out2, out3, NULL, NULL);
}
#endif
