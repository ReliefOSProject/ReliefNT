/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_PROCESSOR_H
#define RELIEFNT_ASM_PROCESSOR_H
static inline void cpu_relax(void)
{
    __asm__ volatile("pause" ::: "memory");
}
static inline void cpuid_count(unsigned int leaf, unsigned int subleaf, unsigned int *a,
                               unsigned int *b, unsigned int *c, unsigned int *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(subleaf) : "memory");
}
static inline void cpuid(unsigned int leaf, unsigned int *a, unsigned int *b,
                         unsigned int *c, unsigned int *d)
{
    cpuid_count(leaf, 0, a, b, c, d);
}
static inline unsigned int hypervisor_cpuid_base(const char *signature, unsigned int leaves)
{
    unsigned int a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    if (!(c & (1u << 31))) return 0;
    for (unsigned int base = 0x40000000; base < 0x40010000; base += 0x100) {
        cpuid(base, &a, &b, &c, &d);
        const unsigned int vendor[] = { b, c, d };
        if (a >= base && a - base >= leaves && !__builtin_memcmp(vendor, signature, 12))
            return base;
    }
    return 0;
}
__attribute__((noreturn)) void x86_64_halt(void);
#endif
