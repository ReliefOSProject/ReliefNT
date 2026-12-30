/*
 * ReliefOS symmetric multiprocessing interface.
 * Provides the CPU topology boundary used by the scheduler and APIC code.
 */
#ifndef RELIEFNT_SMP_H
#define RELIEFNT_SMP_H

#include <reliefnt/types.h>

#define SMP_MAX_CPUS 64u
#define SMP_MEMBARRIER_VECTOR 0x41u
#define SMP_RESCHEDULE_VECTOR 0x42u
#define IRQ_WORK_VECTOR 0xf6u

struct smp_cpu_info {
    uint32_t apic_id;
    uint64_t stack;
    volatile uint32_t online;
    volatile uint32_t started;
};

void smp_init(void);
uint32_t smp_cpu_count(void);
uint32_t smp_current_cpu(void);
/** @brief Check whether the boot CPU advertises RDTSCP or RDPID.
 * @return True when CPU setup can write IA32_TSC_AUX, false for APIC-only lookup.
 */
bool smp_cpu_has_tsc_aux(void);
bool smp_is_ready(void);
void smp_start_aps(void);
void smp_mark_bsp_user_entry(void);
/* Release APs after the BSP has completed initial userland construction. */
void smp_release_aps(void);
void smp_ap_entry(uint32_t cpu_index) __attribute__((noreturn));
bool smp_cpu_online(uint32_t cpu_index);
const struct smp_cpu_info *smp_cpu_info(uint32_t cpu_index);

/** @brief Interrupt an online remote CPU after publishing a reschedule request.
 * @param cpu_index Logical destination CPU, not its physical APIC ID.
 * IRQ/task context with scheduler state already published; no allocation,
 * scheduling or completion wait. Preserves local IRQ state around the bounded
 * APIC submission. Self/offline/invalid targets and the bootstrap phase are
 * ignored; the periodic timer remains a backstop for delivery failures.
 */
void smp_send_reschedule(uint32_t cpu_index);
void arch_irq_work_raise_on(uint32_t cpu);

/** @brief Acknowledge a pending local CPU barrier without taking locks.
 * @return None. IPI/task/spin context, including masked IRQs. Published mode is
 * acquired before invalidation; acknowledgement releases completed effects.
 * Saves/restores local IRQ state to prevent nested acknowledgements.
 */
void smp_membarrier_poll(void);
/**
 * @brief Order online CPUs and wait for every acknowledgement.
 * @param sync_core Also serialize instruction fetch on each target.
 * @return None; preserves the caller's original IRQ state.
 * @note Nonrecursive boot/task context, not NMI-safe. Requests serialize
 * internally while contenders continue polling; caller retains affected data,
 * lifetimes and any execution transaction required by its own operation.
 */
void smp_membarrier(bool sync_core);
/** @brief Invalidate online CPUs before reusing unmapped user or kernel backing.
 * @return None after acknowledgements, preserving the original IRQ state.
 * @note Nonrecursive boot/task context, not NMI-safe. Caller serializes PTE
 * changes and retains backing through this internally serialized rendezvous.
 */
void smp_flush_user_tlb(void);

/** @brief Invalidate CPUs that may retain translations for a single user MM.
 * @param root Physical CR3 of that MM, or zero for an all-CPU flush.
 * @return None after invalidation, preserving the original IRQ state.
 * Same context and backing-lifetime requirements as smp_flush_user_tlb().
 * Shared kernel mappings and changes spanning multiple roots must use the
 * all-CPU interface instead.
 */
void smp_flush_tlb_for_root(uint64_t root);

#endif
