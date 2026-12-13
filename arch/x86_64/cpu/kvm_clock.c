/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/arch.h>
#include <reliefnt/mm.h>
#include <reliefnt/pvclock.h>
#include <reliefnt/smp.h>

#define KVM_CPUID_SIGNATURE 0x40000000u
#define KVM_CPUID_FEATURES 0x40000001u
#define KVM_CLOCKSOURCE2 (1u << 3)
#define KVM_CLOCKSOURCE_STABLE (1u << 24)
#define KVM_MSR_SYSTEM_TIME_NEW 0x4b564d01u

/* The BSP can use the vvar record; APs each own a private cache line. */
struct kvm_clock_cpu {
    struct reliefnt_pvclock_time time;
    const struct reliefnt_pvclock_time *registered;
} __attribute__((aligned(64)));

static struct kvm_clock_cpu cpu_clocks[SMP_MAX_CPUS];
/* Avoid querying the local APIC on machines without a registered clock. */
static bool clock_available;

#ifdef RELIEFNT_KVM_CLOCK_HOST_TEST
extern void kvm_clock_cpuid(uint32_t leaf, uint32_t out[4]);
extern void kvm_clock_write_msr(uint32_t index, uint64_t value);
extern uint64_t kvm_clock_cycles(void);
#else
/** @brief Read one CPUID leaf during local clock registration.
 * @param leaf CPUID leaf.
 * @param out EAX, EBX, ECX and EDX result array.
 */
static void kvm_clock_cpuid(uint32_t leaf, uint32_t out[4])
{
    __asm__ volatile("cpuid" : "=a"(out[0]), "=b"(out[1]),
                     "=c"(out[2]), "=d"(out[3]) : "a"(leaf), "c"(0));
}

/** @brief Register a clock record with the current virtual CPU.
 * @param index MSR advertised by KVM.
 * @param value Clock record guest physical address with enable bit.
 */
static void kvm_clock_write_msr(uint32_t index, uint64_t value)
{
    __asm__ volatile("wrmsr" :: "c"(index), "a"((uint32_t)value),
                     "d"((uint32_t)(value >> 32)) : "memory");
}

/** @brief Sample the current vCPU's TSC inside the shared record's sequence.
 * @return Serialized local TSC value. Caller keeps IRQs disabled.
 */
static uint64_t kvm_clock_cycles(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}
#endif

/** @copydoc arch_sched_clock_init_cpu */
void arch_sched_clock_init_cpu(uint32_t cpu, struct reliefnt_pvclock_time *shared)
{
    if (cpu >= SMP_MAX_CPUS || cpu_clocks[cpu].registered) return;

    uint32_t regs[4];
    kvm_clock_cpuid(1, regs);
    if (!(regs[2] & (1u << 31)) || !(regs[3] & (1u << 4))) return;
    kvm_clock_cpuid(KVM_CPUID_SIGNATURE, regs);
    /* Register only on KVM: EBX, ECX and EDX contain "KVMKVMKVM". */
    if (regs[0] < KVM_CPUID_FEATURES || regs[1] != 0x4b4d564bu ||
        regs[2] != 0x564b4d56u || regs[3] != 0x0000004du)
        return;
    kvm_clock_cpuid(KVM_CPUID_FEATURES, regs);
    const uint32_t required = KVM_CLOCKSOURCE2 | KVM_CLOCKSOURCE_STABLE;
    if ((regs[0] & required) != required) return;

    struct kvm_clock_cpu *clock = &cpu_clocks[cpu];
    struct reliefnt_pvclock_time *record = shared ? shared : &clock->time;
    uint64_t phys = mm_virt_to_phys(record);
    if (!phys || phys % 64) return;
    kvm_clock_write_msr(KVM_MSR_SYSTEM_TIME_NEW, phys | 1);
    clock->registered = record;
    __atomic_store_n(&clock_available, true, __ATOMIC_RELEASE);
}

/** @copydoc arch_sched_clock_us */
bool arch_sched_clock_us(uint64_t *out)
{
    if (!__atomic_load_n(&clock_available, __ATOMIC_ACQUIRE)) return false;
    const struct kvm_clock_cpu *clock = &cpu_clocks[smp_current_cpu()];
    uint64_t ns;
    if (!clock->registered || !reliefnt_pvclock_read(clock->registered, kvm_clock_cycles, &ns))
        return false;
    *out = ns / 1000;
    return true;
}
