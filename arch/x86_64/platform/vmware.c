/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include <asm/vmware.h>
#include <linux/export.h>

/* QEMU can implement the port protocol without advertising VMware CPUID.
 * Only select a privileged hypercall instruction when firmware reports it. */
static unsigned int vmware_mode(void)
{
    static unsigned int cached = UINT32_MAX;
    unsigned int mode = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (mode != UINT32_MAX) return mode;
    unsigned int base = hypervisor_cpuid_base("VMwareVMware", 0x10);
    mode = 0;
    if (base) {
        unsigned int a, b, c, d;
        cpuid(base + 0x10, &a, &b, &c, &d);
        mode = c & (CPUID_VMWARE_FEATURES_ECX_VMCALL | CPUID_VMWARE_FEATURES_ECX_VMMCALL);
    }
    __atomic_store_n(&cached, mode, __ATOMIC_RELEASE);
    return mode;
}

unsigned long vmware_hypercall_slow(unsigned long cmd, unsigned long in1, unsigned long in3,
                                    unsigned long in4, unsigned long in5, u32 *out1,
                                    u32 *out2, u32 *out3, u32 *out4, u32 *out5)
{
    unsigned long ax = VMWARE_HYPERVISOR_MAGIC, bx = in1, cx = cmd;
    unsigned long dx = in3, si = in4, di = in5;
    switch (vmware_mode()) {
    case CPUID_VMWARE_FEATURES_ECX_VMCALL:
        __asm__ volatile("vmcall" : "+a"(ax), "+b"(bx), "+c"(cx), "+d"(dx),
                         "+S"(si), "+D"(di) :: "cc", "memory");
        break;
    case CPUID_VMWARE_FEATURES_ECX_VMMCALL:
        __asm__ volatile("vmmcall" : "+a"(ax), "+b"(bx), "+c"(cx), "+d"(dx),
                         "+S"(si), "+D"(di) :: "cc", "memory");
        break;
    default:
        dx = (dx & ~0xffffUL) | VMWARE_HYPERVISOR_PORT;
        __asm__ volatile("inl %%dx, %%eax" : "+a"(ax), "+b"(bx), "+c"(cx), "+d"(dx),
                         "+S"(si), "+D"(di) :: "cc", "memory");
        break;
    }
    if (out1) *out1 = bx;
    if (out2) *out2 = cx;
    if (out3) *out3 = dx;
    if (out4) *out4 = si;
    if (out5) *out5 = di;
    return ax;
}
EXPORT_SYMBOL(vmware_hypercall_slow);
