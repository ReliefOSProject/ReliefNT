#include <reliefnt/kthread.h>
/*
 * ReliefOS x86_64 IRQ handling: services hardware interrupt requests.
 * Routes timer, input, storage, and device interrupts to kernel subsystems.
 */
#include <reliefnt/console.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/apic.h>
#include <reliefnt/acpi_platform.h>
#include <reliefnt/driver_manager.h>
#include <reliefnt/input.h>
#include <reliefnt/pci_irq.h>
#include <reliefnt/lock.h>
#include <reliefnt/sched.h>
#include <reliefnt/smp.h>
#include <reliefnt/serial.h>
#include <reliefnt/time.h>
#include <reliefnt/trap.h>
#include <reliefnt/userland.h>

#include "../port.h"
#include "../keyboard_led.h"

#define PIC1_COMMAND 0x20
#define PIC1_DATA 0x21
#define PIC2_COMMAND 0xa0
#define PIC2_DATA 0xa1
#define PIC_EOI 0x20
#define PIT_CHANNEL0 0x40
#define PIT_COMMAND 0x43
#define PIT_CHANNEL0_RATE_GENERATOR 0x34
#define PS2_DATA 0x60
/* PS/2 set-1 make code; repeated make codes implement press-and-hold. */
#define KEYCODE_BACKSPACE 14U

static uint64_t proc_irq_counts[SMP_MAX_CPUS][256];
static uint8_t key_states[128];
static uint8_t e0_prefix;
static struct keyboard_led_command keyboard_led = {.applied = 0xff};
static bool irq_uses_local_apic;
static bool irq_uses_ioapic;
static bool irq_restore_allowed;
static void (*acpi_sci_handler)(void *);
static void *acpi_sci_context;
static void (*platform_handler)(void *);
static void *platform_context;

bool irq_platform_install(uint32_t gsi, bool level, bool active_low,
                          void (*handler)(void *), void *context)
{
    if (!irq_uses_ioapic || smp_current_cpu() != 0 || !handler)
        return false;
    uint64_t flags = kernel_irq_save();
    bool installed = !platform_handler && ioapic_platform_claim(gsi, level, active_low);
    if (installed) {
        platform_context = context;
        platform_handler = handler;
    }
    kernel_irq_restore(flags);
    return installed;
}

void irq_platform_enable(bool enable)
{
    if (smp_current_cpu() != 0) return;
    uint64_t flags = kernel_irq_save();
    ioapic_platform_mask(!enable);
    kernel_irq_restore(flags);
}

void irq_platform_remove(void)
{
    if (smp_current_cpu() != 0) return;
    uint64_t flags = kernel_irq_save();
    ioapic_platform_release();
    platform_handler = NULL;
    platform_context = NULL;
    kernel_irq_restore(flags);
}

bool irq_acpi_uses_ioapic(void)
{
    return irq_uses_ioapic;
}

bool irq_acpi_install(uint32_t irq, void (*handler)(void *), void *context)
{
    if (!irq_uses_ioapic || smp_current_cpu() != 0 || !handler)
        return false;
    uint64_t flags = kernel_irq_save();
    bool installed = !acpi_sci_handler && ioapic_route_sci(irq, true);
    if (installed) {
        acpi_sci_context = context;
        acpi_sci_handler = handler;
    }
    kernel_irq_restore(flags);
    return installed;
}

void irq_acpi_remove(uint32_t irq)
{
    uint64_t flags = kernel_irq_save();
    (void)ioapic_route_sci(irq, false);
    acpi_sci_handler = NULL;
    acpi_sci_context = NULL;
    kernel_irq_restore(flags);
}

/**
 * Io wait.
 */
static void io_wait(void)
{
    x86_64_outb(0, 0x80);
}

/**
 * Pic send eoi.
 * @param irq Value supplied by the caller.
 */
static void pic_send_eoi(uint8_t irq)
{
    if (irq >= 8) {
        x86_64_outb(PIC_EOI, PIC2_COMMAND);
    }
    x86_64_outb(PIC_EOI, PIC1_COMMAND);
}

/**
 * Pic remap.
 */
static void pic_remap(void)
{
    x86_64_outb(0xff, PIC1_DATA);
    x86_64_outb(0xff, PIC2_DATA);

    x86_64_outb(0x11, PIC1_COMMAND);
    io_wait();
    x86_64_outb(0x11, PIC2_COMMAND);
    io_wait();
    x86_64_outb(0x20, PIC1_DATA);
    io_wait();
    x86_64_outb(0x28, PIC2_DATA);
    io_wait();
    x86_64_outb(4, PIC1_DATA);
    io_wait();
    x86_64_outb(2, PIC2_DATA);
    io_wait();
    x86_64_outb(0x01, PIC1_DATA);
    io_wait();
    x86_64_outb(0x01, PIC2_DATA);
    io_wait();

    uint8_t mask1 = (uint8_t)~((1u << 0) | (1u << 1) | (1u << 2));
    if (serial_com1_available()) mask1 &= (uint8_t)~(1u << 4);
    uint8_t mask2 = (uint8_t)~(1u << 4);
    x86_64_outb(mask1, PIC1_DATA);
    x86_64_outb(mask2, PIC2_DATA);
    pic_send_eoi(12);
    pic_send_eoi(1);
    pic_send_eoi(0);
}

static void pic_mask_all(void)
{
    x86_64_outb(0xff, PIC1_DATA);
    x86_64_outb(0xff, PIC2_DATA);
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
    x86_64_outb(PIT_CHANNEL0_RATE_GENERATOR, PIT_COMMAND);
    x86_64_outb((uint8_t)(divisor & 0xff), PIT_CHANNEL0);
    x86_64_outb((uint8_t)(divisor >> 8), PIT_CHANNEL0);
    time_set_pit_divisor(divisor);
}

/**
 * Irq init.
 */
void irq_init(void)
{
    bool routed = false;

    __asm__ volatile("cli");
    pic_remap();
    pit_init_100hz();
    irq_uses_local_apic = false;
    irq_uses_ioapic = false;

    if (apic_available()) {
        apic_enable();
        irq_uses_local_apic = apic_enabled();
        if (irq_uses_local_apic && ioapic_available()) {
            routed = ioapic_route_irq(0u, 0x20u, apic_bsp_id()) &&
                     ioapic_route_irq(1u, 0x21u, apic_bsp_id()) &&
                     ioapic_route_irq(12u, 0x2cu, apic_bsp_id());
        }
        if (routed) {
            pic_mask_all();
            irq_uses_ioapic = true;
            serial_tx_set_irq(serial_com1_available() && ioapic_route_irq(4u, 0x24u, apic_bsp_id()));
            console_info("[reliefnt] IOAPIC owns PIT/keyboard/mouse, PIT=%uHz BSP=%u\n",
                           (unsigned)RELIEFNT_TICK_HZ, (unsigned)apic_bsp_id());
            return;
        }
        /* Fall back to the LAPIC virtual-wire bridge.  This keeps legacy PIC
         * delivery alive after SMP enables the BSP local APIC. */
        apic_enable_legacy_pic();
        serial_tx_set_irq(serial_com1_available());
        irq_uses_local_apic = apic_enabled();
        console_info("[reliefnt] PIC virtual-wire owns IRQ0/1/12, PIT=%uHz\n",
                       (unsigned)RELIEFNT_TICK_HZ);
        return;
    }
    serial_tx_set_irq(serial_com1_available());
    console_info("[reliefnt] PIC remapped, PIT=%uHz, IRQ0/1/12 enabled\n",
                   (unsigned)RELIEFNT_TICK_HZ);
}

/**
 * @brief Dispatch and acknowledge a hardware interrupt or timer-return entry.
 * @param frame Borrowed interrupt frame, nullable for an invalid vector.
 * @return Next scheduled task, or NULL. IRQ context; MSI callback finishes
 * W1C acknowledgement before EOI; no registry lock is held across callbacks.
 * A late reschedule IPI may resume its original user frame unchanged.
 */
struct task *irq_dispatch(struct trap_frame *frame)
{
    uint64_t vector = frame ? frame->vector : 0;
    bool from_user = frame && ((frame->cs & 3ULL) == 3ULL);
    uint32_t cpu = smp_current_cpu();
    if (frame && vector < 256 && cpu < SMP_MAX_CPUS)
        __atomic_fetch_add(&proc_irq_counts[cpu][vector], 1, __ATOMIC_RELAXED);
    if (vector == ACPI_SCI_VECTOR) {
        if (acpi_sci_handler)
            acpi_sci_handler(acpi_sci_context);
        apic_eoi();
        return NULL;
    }
    if (vector == PLATFORM_GSI_VECTOR) {
        ioapic_platform_mask(true);
        if (platform_handler)
            platform_handler(platform_context);
        apic_eoi();
        return NULL;
    }
    if (vector >= 0x50 && vector <= 0x5f) {
        pci_irq_dispatch((uint32_t)vector);
        apic_eoi();
        return NULL;
    }
    if (vector == 0x20) {
        time_on_tick();
        serial_tx_tick();
        kmsg_notify_readers();
        if (from_user) {
            uint8_t byte;
            if (keyboard_led_next(&keyboard_led, input_caps_lock_active() ? 4U : 0U,
                                  time_uptime_us(), x86_64_inb(0x64) & 2U, &byte))
                x86_64_outb(byte, PS2_DATA);
        }
        irq_send_eoi(0);
        /* The BSP marks the handoff just before iretq, so a kernel-mode PIT
         * tick can still arrive in that small window.  Only a timer that
         * entered from Ring 3 proves the BSP completed its first user return;
         * releasing APs from a kernel tick lets them race the initial iret
         * and corrupt shared scheduler/address-space state.  Finish this
         * CPU's scheduling decision first as well, so APs never observe the
         * selected task with an unprepared entry frame. */
        if (from_user) {
            struct task *next = userland_schedule_from_timer(frame);
            smp_release_aps();
            return next;
        }
        (void)kthread_preempt(frame);
        return NULL;
    } else if (vector == 0x21) {
        /* A polled controller reply may leave a latched IRQ1 after its byte
         * was consumed. Do not publish stale data or steal an AUX byte. */
        if ((x86_64_inb(0x64) & 0x21u) != 0x01u) {
            irq_send_eoi(1);
            return NULL;
        }
        uint8_t scancode = x86_64_inb(PS2_DATA);
        if (keyboard_led_reply(&keyboard_led, scancode)) {
            /* Controller replies must not enter the keyboard scan-code stream. */
        } else if (scancode == 0xe0) {
            e0_prefix = 1;
        } else if (scancode != 0xe1) {
            uint8_t keycode = scancode & 0x7f;
            uint8_t pressed = (scancode & 0x80) == 0;
            if (e0_prefix) {
                switch (keycode) {
                case 0x1d:
                    keycode = 116;
                    break;
                case 0x38:
                    keycode = 115;
                    break;
                case 0x5b:
                    keycode = 112;
                    break;
                case 0x5c:
                    keycode = 113;
                    break;
                case 0x5d:
                    keycode = 114;
                    break;
                default:
                    break;
                }
                e0_prefix = 0;
            }
            if (keycode < sizeof(key_states) && key_states[keycode] != pressed) {
                key_states[keycode] = pressed;
                input_handle_scancode(keycode, pressed);
            } else if (keycode < sizeof(key_states) && pressed && keycode == KEYCODE_BACKSPACE) {
                /* The keyboard controller repeats make codes while a key is
                 * held. Forward Backspace repeats so text fields, terminals
                 * and the console keep erasing without retyping the key. */
                input_handle_scancode(keycode, 1);
            }
        }
        irq_send_eoi(1);
    } else if (vector == 0x24) {
        serial_tx_irq();
        irq_send_eoi(4);
    } else if (vector == 0x2c) {
        driver_manager_mouse_poll();
        irq_send_eoi(12);
    } else if (vector == 0x40) {
        /* Every CPU uses its LAPIC for preemption independently of the PIT.
         * Only the BSP's vector 0x20 advances global time and CPU tick stats;
         * this vector requests scheduling without manufacturing wall time. */
        apic_eoi();
        if (apic_timer_complete) apic_timer_complete();
        sched_on_cpu_tick();
        if (from_user) {
            struct task *next = userland_schedule_from_timer(frame);
            return next;
        }
        (void)kthread_preempt(frame);
        return NULL;
    } else if (vector == SMP_RESCHEDULE_VECTOR) {
        /* Readiness is already published. Only an unlocked retained kernel
         * thread may switch its private CPL0 stack here; syscall/idle/IRQ
         * stacks keep the original return path. No pressure reclaim here. */
        apic_eoi();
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
        return NULL;
    } else if (vector == 0xff) {
        /* Spurious local-APIC interrupts have no work to dispatch. */
        apic_eoi();
        return NULL;
    } else {
        irq_send_eoi(0);
    }
    return NULL;
}

/* x86_64 local interrupt state used by kernel synchronization. */

uint64_t kernel_irq_save(void)
{
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

void kernel_irq_restore(uint64_t flags)
{
    if ((flags & (1ULL << 9)) && irq_restore_allowed) {
        __asm__ volatile("sti" : : : "memory");
    } else {
        __asm__ volatile("cli" : : : "memory");
    }
}

void irq_allow_restore(void)
{
    irq_restore_allowed = true;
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
/** @brief Emit per-CPU actual interrupt deliveries using vector identities.
 * @param s Required slice. Atomic observations, no callback/code addresses.
 */
void irq_proc_emit(struct text_stream *s)
{
    uint32_t count = smp_cpu_count();
    if (count > SMP_MAX_CPUS)
        count = SMP_MAX_CPUS;
    text_string(s, "           ");
    for (unsigned c = 0; c < count; ++c) {
        text_string(s, " CPU");
        text_unsigned(s, c);
    }
    text_string(s, "\n");
    for (unsigned v = 32; v < 256; ++v) {
        uint64_t sum = 0;
        for (unsigned c = 0; c < count; ++c)
            sum += __atomic_load_n(&proc_irq_counts[c][v], __ATOMIC_RELAXED);
        if (!sum)
            continue;
        text_unsigned(s, v);
        text_string(s, ":");
        for (unsigned c = 0; c < count; ++c) {
            text_string(s, " ");
            text_unsigned(s, __atomic_load_n(&proc_irq_counts[c][v], __ATOMIC_RELAXED));
        }
        text_string(s, "  x86-vector ");
        text_string(s, v == 0x20                ? "timer"
                       : v == 0x21              ? "keyboard"
                       : v == 0x2c              ? "mouse"
                       : v >= 0x50 && v <= 0x5f ? "PCI-MSI"
                                                : "interrupt");
        text_string(s, "\n");
    }
}
