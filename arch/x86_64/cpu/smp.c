/*
 * ReliefOS x86_64 symmetric multiprocessing.
 *
 * APs are started only after paging, the BSP GDT, and the IDT are ready. The
 * low-memory trampoline is copied from the kernel image and patched for one AP
 * at a time, which keeps the SIPI entry position-independent and avoids
 * reserving a permanent low-memory allocator range.
 */
#include <linux/irqflags.h>
#include <asm/apic.h>
#include <asm/processor.h>
#include <asm/reboot.h>
#include <asm/irq_vectors.h>
#include <linux/delay.h>
#include <reliefnt/arch.h>
#include <reliefnt/console.h>
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>
#include <reliefnt/pat.h>
#include <reliefnt/sched.h>
#include <reliefnt/smp.h>
#include <linux/cpumask.h>
#include <linux/irq.h>
#include <reliefnt/inventory.h>
#include <reliefnt/userland.h>

#include "../idt.h"

#define AP_TRAMPOLINE_PHYS 0x8000ULL
#define AP_TRAMPOLINE_VECTOR ((uint8_t)(AP_TRAMPOLINE_PHYS >> 12))
#define AP_STACK_PAGES 32u
/* Conservative periodic preemption rate for a virtual LAPIC. The BSP PIT
 * remains the authoritative 100 Hz wall clock; this only prevents an AP's
 * compute-bound user task from monopolising that CPU. */

extern uint8_t smp_trampoline_start[];
extern uint8_t smp_trampoline_end[];
extern uint8_t smp_trampoline_cr3_imm[];
extern uint8_t smp_trampoline_stack_imm[];
extern uint8_t smp_trampoline_physbits_imm[];
extern uint8_t smp_trampoline_cpu_imm[];
extern uint8_t smp_trampoline_entry_imm[];
extern uint8_t smp_trampoline_gdtr_base[];
extern uint8_t smp_trampoline_gdtr[];
extern uint8_t smp_trampoline_gdt[];
extern uint8_t smp_trampoline_pmode_off[];
extern uint8_t smp_trampoline_longmode_off[];
extern uint8_t smp_trampoline_pmode[];
extern uint8_t smp_trampoline_longmode[];

static struct smp_cpu_info cpus[SMP_MAX_CPUS];
static uint32_t cpu_count = 1;
static volatile uint32_t smp_ready;
static volatile uint32_t smp_scheduler_started;
static volatile uint32_t smp_bsp_user_entry_pending;


static uint32_t trampoline_offset(const uint8_t *symbol)
{
    return (uint32_t)(symbol - smp_trampoline_start);
}

/** @brief Prepare the low AP trampoline with a checked root and CPU requirements.
 * @param index Discovered logical CPU index passed to the AP entry.
 * @param stack_top Exclusive top of its already allocated direct-map stack.
 * BSP only; caller checks that the shared CR3 fits the 32-bit startup path.
 */
static void copy_trampoline_for(uint32_t index, uint64_t stack_top)
{
    uint8_t *destination = (uint8_t *)(uintptr_t)AP_TRAMPOLINE_PHYS;
    uint32_t size = (uint32_t)(smp_trampoline_end - smp_trampoline_start);
    uint32_t gdt_address;
    uint32_t gdtr_address;
    uint32_t longmode_address;
    for (uint32_t i = 0; i < size; ++i) destination[i] = smp_trampoline_start[i];

    gdtr_address = (uint32_t)(AP_TRAMPOLINE_PHYS + trampoline_offset(smp_trampoline_gdtr));
    gdt_address = (uint32_t)(AP_TRAMPOLINE_PHYS + trampoline_offset(smp_trampoline_gdt));
    *(uint16_t *)(destination + trampoline_offset(smp_trampoline_gdtr_base)) =
        (uint16_t)gdtr_address;
    *(uint32_t *)(destination + trampoline_offset(smp_trampoline_gdtr) + 2u) = gdt_address;
    gdt_address = (uint32_t)(AP_TRAMPOLINE_PHYS + trampoline_offset(smp_trampoline_pmode));
    longmode_address = (uint32_t)(AP_TRAMPOLINE_PHYS + trampoline_offset(smp_trampoline_longmode));
    *(uint16_t *)(destination + trampoline_offset(smp_trampoline_pmode_off)) =
        (uint16_t)gdt_address;
    *(uint32_t *)(destination + trampoline_offset(smp_trampoline_longmode_off)) =
        longmode_address;
    *(uint32_t *)(destination + trampoline_offset(smp_trampoline_cr3_imm)) =
        (uint32_t)paging_kernel_cr3();
    *(destination + trampoline_offset(smp_trampoline_physbits_imm)) = paging_physical_bits();
    *(uint64_t *)(destination + trampoline_offset(smp_trampoline_stack_imm)) = stack_top;
    *(uint32_t *)(destination + trampoline_offset(smp_trampoline_cpu_imm)) = index;
    *(uint64_t *)(destination + trampoline_offset(smp_trampoline_entry_imm)) =
        (uint64_t)(uintptr_t)smp_ap_entry;
    __asm__ volatile("wbinvd" : : : "memory");
}

void smp_init(void)
{
    uint32_t discovered = apic_cpu_count();
    cpu_count = discovered &&
                discovered <= SMP_MAX_CPUS ? discovered : 1;
    for (uint32_t i = 0; i < SMP_MAX_CPUS; ++i) {
        cpus[i] = (struct smp_cpu_info){0};
        if (i < cpu_count) cpus[i].apic_id = apic_cpu_id_at(i);
    }
    if (!cpu_count) cpu_count = 1;
    cpumask_setall(&__cpu_possible_mask);
    cpumask_setall(&__cpu_present_mask);
    cpumask_clear(&__cpu_online_mask);
    for (uint32_t i = 0; i < cpu_count; ++i) {
        if (cpus[i].apic_id == apic_bsp_id()) {
            cpu_inventory_capture(i);
            cpumask_set_cpu(i, &__cpu_online_mask);
            cpus[i].online = 1;
            cpus[i].started = 1;
            break;
        }
    }
    smp_ready = cpu_count <= 1;
    smp_scheduler_started = cpu_count <= 1;
    smp_bsp_user_entry_pending = cpu_count <= 1;
    console_info("[reliefnt] SMP topology CPUs=%u BSP APIC=%u discovered=%u\n",
                   (unsigned)cpu_count, (unsigned)apic_bsp_id(),
                   (unsigned)discovered);
}

void smp_mark_bsp_user_entry(void)
{
    __asm__ volatile("mfence" : : : "memory");
    smp_bsp_user_entry_pending = 1;
    __asm__ volatile("mfence" : : : "memory");
}

void smp_release_aps(void)
{
    if (cpu_count > 1 && !smp_bsp_user_entry_pending) {
        return;
    }
    /* One user-mode timer proves the first iret completed; wait for the next
     * one so the BSP has also completed a full scheduler handoff and is no
     * longer returning through the bootstrap path when APs start selecting
     * tasks from the shared table. */
    if (cpu_count > 1 && smp_bsp_user_entry_pending == 1) {
        __asm__ volatile("mfence" : : : "memory");
        smp_bsp_user_entry_pending = 2;
        __asm__ volatile("mfence" : : : "memory");
        return;
    }
    __asm__ volatile("mfence" : : : "memory");
    smp_scheduler_started = 1;
    __asm__ volatile("mfence" : : : "memory");
}

uint32_t smp_cpu_count(void) { return cpu_count; }

/* -1: unprobed, 0: APIC, 1: RDTSCP, 2: nonserializing RDPID. */
static int smp_cpu_aux_method = -1;

/** @brief Return the CPU-ID method cached during boot, probing CPUID on first use. */
static inline int smp_get_cpu_aux_method(void)
{
    if (smp_cpu_aux_method < 0) {
        uint32_t a, b, c, d;
        __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                         : "a"(0u), "c"(0u));
        uint32_t maximum = a;
        int method = 0;
        if (maximum >= 7u) {
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                             : "a"(7u), "c"(0u));
            if (c & (1u << 22)) method = 2;
        }
        if (!method) {
            __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                             : "a"(0x80000000u), "c"(0u));
            if (a >= 0x80000001u) {
                __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                                 : "a"(0x80000001u), "c"(0u));
                if (d & (1u << 27)) method = 1;
            }
        }
        smp_cpu_aux_method = method;
    }
    return smp_cpu_aux_method;
}

/** @copydoc smp_cpu_has_tsc_aux */
bool smp_cpu_has_tsc_aux(void)
{
    return smp_get_cpu_aux_method() != 0;
}

uint32_t smp_current_cpu(void)
{
    /* Both instructions read the per-CPU IA32_TSC_AUX installed at GDT init.
     * CPU identification needs no timestamp or serialization; prefer RDPID
     * when advertised, retaining RDTSCP and early-boot APIC fallbacks. */
    int method = smp_get_cpu_aux_method();
    if (method == 2) {
        uint64_t aux;
        __asm__ volatile("rdpid %0" : "=r"(aux) :: "memory");
        if (aux != 0 && aux <= SMP_MAX_CPUS) return (uint32_t)aux - 1u;
    } else if (method == 1) {
        uint32_t lo, hi, aux;
        __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux) :: "memory");
        (void)lo; (void)hi;
        if (aux != 0 && aux <= SMP_MAX_CPUS) return aux - 1u;
    }
    uint32_t id = apic_id();
    for (uint32_t i = 0; i < cpu_count; ++i) {
        if (cpus[i].apic_id == id) return i;
    }
    return 0;
}

bool smp_is_ready(void) { return smp_ready != 0; }

bool smp_cpu_online(uint32_t cpu_index)
{
    return cpu_index < cpu_count && cpus[cpu_index].online != 0;
}

const struct smp_cpu_info *smp_cpu_info(uint32_t cpu_index)
{
    return cpu_index < cpu_count ? &cpus[cpu_index] : 0;
}

/** @brief Submit a remote scheduler IPI only after the bootstrap handoff.
 * @param cpu_index Logical destination; invalid, offline and self are no-ops.
 * Caller publishes its reschedule flag before entry. Preserves local IRQs and
 * serializes this CPU's APIC ICR writes against maskable interrupt senders.
 * No scheduling, allocation, acknowledgement wait or task ownership transfer.
 */
void smp_send_reschedule(uint32_t cpu_index)
{
    unsigned long flags;
    local_irq_save(flags);
    if (__atomic_load_n(&smp_scheduler_started, __ATOMIC_ACQUIRE) &&
        cpu_index < cpu_count && cpu_index < SMP_MAX_CPUS &&
        __atomic_load_n(&cpus[cpu_index].online, __ATOMIC_ACQUIRE) &&
        cpu_index != smp_current_cpu())
        apic_send_ipi(cpus[cpu_index].apic_id, SMP_RESCHEDULE_VECTOR);
    local_irq_restore(flags);
}

void stop_this_cpu(void *unused)
{
    (void)unused;
    local_irq_disable();
    unsigned int cpu = smp_current_cpu();
    if (cpu < SMP_MAX_CPUS)
        __atomic_store_n(&cpus[cpu].online, 0, __ATOMIC_RELEASE);
    x86_64_halt();
}

/** @brief Request final CPU stop using the dedicated x86 reboot vector. */
void smp_send_stop(void)
{
    unsigned int this_cpu = smp_current_cpu();
    unsigned long flags;
    local_irq_save(flags);
    for (unsigned int cpu = 0; cpu < cpu_count; ++cpu)
        if (cpu != this_cpu && smp_cpu_online(cpu))
            apic_send_ipi(cpus[cpu].apic_id, REBOOT_VECTOR);
    local_irq_restore(flags);
    for (unsigned int count = 0; count < 10000 && num_online_cpus() > 1; ++count)
        udelay(100);
}

void arch_irq_work_raise_on(uint32_t cpu)
{
    unsigned long flags;
    local_irq_save(flags);
    if (__atomic_load_n(&smp_scheduler_started, __ATOMIC_ACQUIRE) &&
        cpu < cpu_count && cpu < SMP_MAX_CPUS &&
        __atomic_load_n(&cpus[cpu].online, __ATOMIC_ACQUIRE))
        apic_send_ipi(cpus[cpu].apic_id, IRQ_WORK_VECTOR);
    local_irq_restore(flags);
}

/** @brief Start application processors with allocator-backed direct-map stacks.
 * @return None; failed AP startup retains its stack for delayed SIPI safety.
 */
void smp_start_aps(void)
{
    if (paging_kernel_cr3() > UINT32_MAX || !paging_physical_bits()) {
        console_error("[reliefnt] SMP bootstrap root or physical width is unsupported\n");
        smp_ready = 1;
        return;
    }
    if (smp_ready || cpu_count <= 1 || !apic_available()) {
        smp_ready = 1;
        return;
    }
    /* irq_init() already configured the BSP LAPIC and its external interrupt
     * delivery mode.  Reinitializing it here would mask LINT0 and break the
     * virtual-wire PIC fallback after the first user-mode transition. */
    if (!apic_enabled()) {
        apic_enable();
    }
    for (uint32_t i = 0; i < cpu_count; ++i) {
        uint64_t stack;
        uint8_t *stack_map;
        uint32_t id = cpus[i].apic_id;
        if (cpus[i].online || id == apic_bsp_id() || id > 0xffu) continue;
        /* Never issue INIT/SIPI to the current processor.  This guard also
         * protects against malformed MADT tables that duplicate the BSP ID
         * after topology discovery. */
        if (id == apic_id()) {
            cpumask_set_cpu(i, &__cpu_online_mask);
            cpus[i].online = 1;
            cpus[i].started = 1;
            console_info("[reliefnt] SMP CPU%u is current BSP APIC=%u\n",
                           (unsigned)i, (unsigned)id);
            continue;
        }
        stack = mm_alloc_pages(AP_STACK_PAGES);
        if (!stack) {
            console_error("[reliefnt] SMP AP%u stack allocation failed\n", (unsigned)i);
            continue;
        }
        stack_map = (uint8_t *)mm_phys_to_virt(stack);
        if (!stack_map) {
            mm_free_pages(stack, AP_STACK_PAGES);
            console_error("[reliefnt] SMP AP%u stack is outside the direct map\n", (unsigned)i);
            continue;
        }
        cpus[i].stack = (uint64_t)(uintptr_t)stack_map +
                        (uint64_t)AP_STACK_PAGES * 4096ULL;
        cpus[i].started = 1;
        copy_trampoline_for(i, cpus[i].stack);
        apic_send_init(id);
        apic_send_startup(id, AP_TRAMPOLINE_VECTOR);
        for (volatile uint32_t delay = 0; delay < 100000u; ++delay) {
            __asm__ volatile("pause");
        }
        apic_send_startup(id, AP_TRAMPOLINE_VECTOR);
        for (uint32_t wait = 0; wait < 5000000u && !cpus[i].online; ++wait) {
            __asm__ volatile("pause");
        }
        if (!cpus[i].online) {
            cpus[i].started = 0;
            /* Do not release a timed-out AP stack: a delayed SIPI may still
             * enter the trampoline and use it after this barrier expires. */
            console_error("[reliefnt] SMP APIC %u failed to come online\n", (unsigned)id);
        } else {
            console_info("[reliefnt] SMP CPU%u APIC=%u online\n", (unsigned)i, (unsigned)id);
        }
    }
    smp_ready = 1;
    uint32_t online = 0;
    for (uint32_t i = 0; i < cpu_count; ++i) online += cpus[i].online != 0;
    console_log(online < cpu_count ? CONSOLE_LOG_WARN : CONSOLE_LOG_INFO,
                "[reliefnt] SMP ready online=%u/%u\n", (unsigned)online, (unsigned)cpu_count);
}

void smp_ap_entry(uint32_t cpu_index)
{
    __asm__ volatile("cli");
    if (cpu_index >= cpu_count || cpus[cpu_index].apic_id != apic_id()) {
        cpu_index = smp_current_cpu();
    }
    if (cpu_index >= cpu_count || !cpus[cpu_index].stack) {
        for (;;) __asm__ volatile("hlt");
    }
    arch_ap_init(cpu_index, (void *)(uintptr_t)cpus[cpu_index].stack);
    arch_sched_clock_init_cpu(cpu_index, NULL);
    /* The BSP initialized the shared IDT before AP startup.  Loading it is
     * sufficient; rebuilding entries here races the BSP and can expose a
     * partially written interrupt gate. */
    idt_load();
    if (!arch_pat_ap_init()) {
        console_error("[reliefnt] AP %u cannot honor the boot cache policy; keeping it offline\n",cpu_index);
        for (;;) __asm__ volatile("hlt");
    }
    apic_enable();
    if (cpu_index < cpu_count) {
        cpu_inventory_capture(cpu_index);
        cpumask_set_cpu(cpu_index, &__cpu_online_mask);
        cpus[cpu_index].online = 1;
        irq_affinity_online_cpu(cpu_index);
    }
    /* The BSP creates and prepares the initial user tasks immediately after
     * smp_start_aps(). Do not let an AP race that first transition or invoke
     * lazy ELF loading while the bootstrap CPU still owns the task table. */
    while (!smp_scheduler_started) {
        smp_membarrier_poll();
        __asm__ volatile("pause" : : : "memory");
    }
    /* No device IRQ is routed to an AP. Its local timer is sufficient for
     * preemption and sends vector 0x40 through the shared, immutable IDT. */
    apic_timer_init(0x40u, APIC_SCHED_TICK_HZ, APIC_SCHED_FALLBACK_COUNT);
    for (;;) {
        struct task_struct *next;
        struct trap_frame *frame;
        uint64_t cr3;

        next = userland_schedule_from_frame(NULL);
        frame = sched_task_frame(next);
        cr3 = sched_task_cr3(next);
        if (frame && cr3) {
            arch_enter_user_frame(frame, cr3);
        }
        /* Normally userland_schedule_from_frame waits until it has a READY
         * task. This is a defensive idle path for a rejected task frame. */
        __asm__ volatile("sti; hlt; cli" : : : "memory");
    }
}
