#include <reliefnt/kthread.h>
#include <linux/acpi.h>
#include <asm/reboot.h>
#include <asm/irq_vectors.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/irq.h>
#include <linux/interrupt.h>
#include <linux/seq_file.h>
#include <linux/irq_work.h>
#include <linux/irqflags.h>
/*
 * ReliefOS x86_64 IRQ handling: services hardware interrupt requests.
 * Routes timer, input, storage, and device interrupts to kernel subsystems.
 */
#include <reliefnt/console.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/proc_stats.h>
#include <asm/apic.h>
#include <asm/io_apic.h>
#include <asm/irqdomain.h>
#include <reliefnt/lock.h>
#include <reliefnt/sched.h>
#include <reliefnt/smp.h>
#include <reliefnt/time.h>
#include <reliefnt/trap.h>
#include <reliefnt/userland.h>

#include <linux/io.h>

#define PIC1_COMMAND 0x20
#define PIC1_DATA 0x21
#define PIC2_COMMAND 0xa0
#define PIC2_DATA 0xa1
#define PIC_EOI 0x20
#define PIT_CHANNEL0 0x40
#define PIT_COMMAND 0x43
#define PIT_CHANNEL0_RATE_GENERATOR 0x34
static uint64_t proc_irq_counts[SMP_MAX_CPUS][256];
static bool irq_uses_local_apic;
static bool irq_uses_ioapic;
static void io_wait(void)
{
    outb(0, 0x80);
}

/**
 * Pic send eoi.
 * @param irq Value supplied by the caller.
 */
static void pic_send_eoi(uint8_t irq)
{
    if (irq >= 8) {
        outb(PIC_EOI, PIC2_COMMAND);
    }
    outb(PIC_EOI, PIC1_COMMAND);
}

/**
 * Pic remap.
 */
static void pic_remap(void)
{
    outb(0xff, PIC1_DATA);
    outb(0xff, PIC2_DATA);

    outb(0x11, PIC1_COMMAND);
    io_wait();
    outb(0x11, PIC2_COMMAND);
    io_wait();
    outb(0x20, PIC1_DATA);
    io_wait();
    outb(0x28, PIC2_DATA);
    io_wait();
    outb(4, PIC1_DATA);
    io_wait();
    outb(2, PIC2_DATA);
    io_wait();
    outb(0x01, PIC1_DATA);
    io_wait();
    outb(0x01, PIC2_DATA);
    io_wait();

    /* Keep the PIT and cascade enabled. Drivers enable other lines when
     * their first action is installed by the IRQ core. */
    outb((uint8_t)~((1u << 0) | (1u << 2)), PIC1_DATA);
    outb(0xff, PIC2_DATA);
    pic_send_eoi(12);
    pic_send_eoi(1);
    pic_send_eoi(0);
}

static void pic_mask_all(void)
{
    outb(0xff, PIC1_DATA);
    outb(0xff, PIC2_DATA);
}

/**
 * @brief Mask every legacy PIC input before the kernel IDT exists.
 *
 * Firmware leaves the PIC unmasked and the PIT running, so IRQ0 is already
 * pending when the kernel starts.  irq_init() remaps and unmasks what it
 * needs; until then no hardware interrupt may reach the CPU, because a
 * restored IF bit would deliver it through the firmware IDT.
 */
void irq_mask_legacy_pic(void)
{
    pic_mask_all();
}

static void irq_send_eoi(uint8_t irq)
{
    if (!irq_uses_ioapic) {
        pic_send_eoi(irq);
    }
    /* The local APIC accepts every maskable interrupt that reaches this CPU,
     * IOAPIC-routed or PIC virtual-wire, so each one needs an APIC EOI as
     * well.  Do not gate this on irq_init()'s routing decision: a handler can
     * run before irq_init() programs any route, and missing that EOI wedges
     * the APIC's in-service bit and stops the tick forever. */
    apic_eoi();
}

/**
 * Pit init 100hz.
 */
static void pit_init_100hz(void)
{
    uint16_t divisor = (uint16_t)((1193182 + RELIEFNT_TICK_HZ / 2) / RELIEFNT_TICK_HZ);
    /* Mode 2 delivers one pulse per period and counts down from the reload
     * value once per period, which the uptime interpolation relies on. */
    outb(PIT_CHANNEL0_RATE_GENERATOR, PIT_COMMAND);
    outb((uint8_t)(divisor & 0xff), PIT_CHANNEL0);
    outb((uint8_t)(divisor >> 8), PIT_CHANNEL0);
    time_set_pit_divisor(divisor);
}

static void isa_set_mask(struct irq_data *data, bool masked)
{
    unsigned int port = data->hwirq < 8 ? PIC1_DATA : PIC2_DATA;
    uint8_t bit = 1u << (data->hwirq & 7);
    uint8_t mask = inb(port);
    outb(masked ? mask | bit : mask & ~bit, port);
}

static void isa_mask(struct irq_data *data) { isa_set_mask(data, true); }
static void isa_unmask(struct irq_data *data) { isa_set_mask(data, false); }
static const struct irq_chip isa_chip = {
    .name = "XT-PIC",
    .irq_mask = isa_mask,
    .irq_unmask = isa_unmask,
};

static irqreturn_t timer_interrupt(int irq, void *data)
{
    (void)irq;
    (void)data;
    time_on_tick();
    kmsg_notify_readers();
    return IRQ_HANDLED;
}

/**
 * Irq init.
 */
void irq_init(void)
{
    local_irq_disable();
    softirq_init();
    arch_early_irq_init();
    /* Keep legacy line numbers out of the dynamic descriptor allocator. */
    if (irq_alloc_descs(0, 0, 16, -1) < 0)
        console_warn("[irq] cannot reserve ISA interrupt descriptors\n");
    pic_remap();
    pit_init_100hz();
    irq_uses_local_apic = false;
    if (apic_available()) {
        apic_enable();
        irq_uses_local_apic = apic_enabled();
        if (irq_uses_local_apic && x86_vector_domain) setup_IO_APIC();
    }
    irq_uses_ioapic = acpi_irq_model == ACPI_IRQ_MODEL_IOAPIC;
    if (irq_uses_ioapic) {
        pic_mask_all();
    } else {
        if (irq_uses_local_apic) apic_enable_legacy_pic();
        for (unsigned int irq = 0; irq < 16; ++irq)
            if (irq != 2) irq_set_chip(irq, &isa_chip);
    }
    if (request_irq(0, timer_interrupt, IRQF_TIMER | IRQF_NOBALANCING, "timer", NULL))
        console_warn("[irq] cannot register timer interrupt\n");
    console_info("[irq] %s owns ISA routing, PIT=%uHz BSP=%u\n",
                 irq_uses_ioapic ? "IOAPIC" : "8259", (unsigned)RELIEFNT_TICK_HZ,
                 (unsigned)apic_bsp_id());
}

/**
 * @brief Dispatch and acknowledge a hardware interrupt or timer-return entry.
 * @param frame Borrowed interrupt frame, nullable for an invalid vector.
 * @return Next scheduled task, or NULL. IRQ context; MSI callback finishes
 * W1C acknowledgement before EOI; no registry lock is held across callbacks.
 * A late reschedule IPI may resume its original user frame unchanged.
 */
struct task_struct *irq_dispatch(struct trap_frame *frame)
{
    uint64_t vector = frame ? frame->vector : 0;
    bool from_user = frame && ((frame->cs & 3ULL) == 3ULL);
    uint32_t cpu = smp_current_cpu();
    if (frame && vector < 256 && cpu < SMP_MAX_CPUS)
        __atomic_fetch_add(&proc_irq_counts[cpu][vector], 1, __ATOMIC_RELAXED);
    irq_enter();
    if (vector == REBOOT_VECTOR) {
        apic_eoi();
        stop_this_cpu(NULL);
    }
    if (vector == IRQ_WORK_VECTOR) {
        apic_eoi();
        irq_work_run();
        irq_exit();
        return NULL;
    }
    if (vector >= FIRST_DEVICE_VECTOR && vector < FIRST_SYSTEM_VECTOR && vector != IA32_SYSCALL_VECTOR) {
        generic_handle_domain_irq(x86_vector_domain, vector);
        apic_eoi();
        irq_exit();
        return NULL;
    }
    if (vector == 0x20) {
        generic_handle_irq(0);
        irq_send_eoi(0);
        irq_work_tick();
        irq_exit();
        /* The BSP marks the handoff just before iretq, so a kernel-mode PIT
         * tick can still arrive in that small window.  Only a timer that
         * entered from Ring 3 proves the BSP completed its first user return;
         * releasing APs from a kernel tick lets them race the initial iret
         * and corrupt shared scheduler/address-space state.  Finish this
         * CPU's scheduling decision first as well, so APs never observe the
         * selected task with an unprepared entry frame. */
        if (from_user) {
            struct task_struct *next = userland_schedule_from_timer(frame);
            smp_release_aps();
            return next;
        }
        (void)kthread_preempt(frame);
        return NULL;
    } else if (vector > 0x20 && vector < 0x30) {
        unsigned int irq = vector - 0x20;
        generic_handle_irq(irq);
        irq_send_eoi(irq);
    } else if (vector == 0x40) {
        /* Every CPU uses its LAPIC for preemption independently of the PIT.
         * Only the BSP's vector 0x20 advances global time and CPU tick stats;
         * this vector requests scheduling without manufacturing wall time. */
        apic_eoi();
        if (apic_timer_complete) apic_timer_complete();
        irq_work_tick();
        sched_on_cpu_tick();
        irq_exit();
        if (from_user) {
            struct task_struct *next = userland_schedule_from_timer(frame);
            return next;
        }
        (void)kthread_preempt(frame);
        return NULL;
    } else if (vector == SMP_RESCHEDULE_VECTOR) {
        /* Readiness is already published. Only an unlocked retained kernel
         * thread may switch its private CPL0 stack here; syscall/idle/IRQ
         * stacks keep the original return path. No pressure reclaim here. */
        apic_eoi();
        irq_exit();
        if (from_user) {
            /* A syscall or timer may already have consumed the request.
             * A bound context can arrive after that pass's service check
             * and before selection clears the flag; check its queue too. */
            if (!sched_current_cpu_needs_resched() && !kthread_runnable()) return NULL;
            return userland_schedule_from_frame(frame);
        }
        (void)kthread_preempt(frame);
        return NULL;
    } else if (vector == SMP_MEMBARRIER_VECTOR) {
        smp_membarrier_poll();
        apic_eoi();
    } else if (vector == 0xff) {
        /* Spurious local-APIC interrupts have no work to dispatch. */
        apic_eoi();
    } else {
        irq_send_eoi(0);
        irq_work_tick();
    }
    irq_exit();
    return NULL;
}

/** @brief Sum delivered hardware vectors without taking IRQ-shared locks.
 * @return Approximate monotonic total; no allocation or ownership change.
 */
uint64_t irq_proc_total(void)
{
    uint64_t total = 0;
    for (unsigned c = 0; c < SMP_MAX_CPUS; ++c)
        for (unsigned v = 32; v < 256; ++v)
            total += __atomic_load_n(&proc_irq_counts[c][v], __ATOMIC_RELAXED);
    return total;
}

int arch_show_interrupts(struct seq_file *p, int prec)
{
    static const struct {
        unsigned int vector;
        const char *tag, *name;
    } lines[] = {
        { 0x40, "LOC", "Local timer interrupts" },
        { SPURIOUS_APIC_VECTOR, "SPU", "Spurious interrupts" },
        { IRQ_WORK_VECTOR, "IWI", "IRQ work interrupts" },
        { SMP_RESCHEDULE_VECTOR, "RES", "Rescheduling interrupts" },
        { SMP_MEMBARRIER_VECTOR, "CAL", "Function call interrupts" },
    };
    for (unsigned int i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
        seq_printf(p, "%*s:", prec, lines[i].tag);
        unsigned int cpu;
        for_each_online_cpu(cpu)
            seq_printf(p, " %10llu", (unsigned long long)__atomic_load_n(
                       &proc_irq_counts[cpu][lines[i].vector], __ATOMIC_RELAXED));
        seq_printf(p, "  %s\n", lines[i].name);
    }
    return 0;
}
