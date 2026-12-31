/* Check the IRQ dispatcher boundary; controller byte ownership is tested separately. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../arch/x86_64/interrupt/irq.c"

static unsigned keyboard_irqs, eois, irq_depth;
static unsigned apic_eois, timer_entries, timer_pic_eois, timer_apic_eois;
static unsigned frame_entries, local_ticks, global_ticks;
static unsigned kmsg_notifications;
static unsigned kernel_resched_hooks;
static bool resched_pending, kthread_ready, resched_at_ack;
static uint32_t fixture_cpu;
struct irq_domain *x86_vector_domain;

void outb(uint8_t value, uint16_t port)
{
    assert(value == 0x20 && port == 0x20);
    ++eois;
}

void irq_enter(void)
{
    assert(!irq_depth);
    ++irq_depth;
}

void irq_exit(void)
{
    assert(irq_depth == 1);
    --irq_depth;
}

int generic_handle_irq(unsigned int irq)
{
    assert(irq_depth == 1);
    if (!irq)
        assert(timer_interrupt(irq, NULL) == IRQ_HANDLED);
    else {
        assert(irq == 1);
        ++keyboard_irqs;
    }
    return 0;
}

int generic_handle_domain_irq(struct irq_domain *domain, unsigned int hwirq)
{
    (void)domain;
    (void)hwirq;
    abort();
}

void stop_this_cpu(void *unused)
{
    (void)unused;
    abort();
}

void irq_work_run(void) { abort(); }
void irq_work_tick(void) { assert(irq_depth == 1); }

void apic_eoi(void)
{
    ++apic_eois;
    if (resched_at_ack) {
        resched_pending = true;
        resched_at_ack = false;
    }
}
void time_on_tick(void) { ++global_ticks; }
/** @brief Count kernel log notifications from the global timer. */
void kmsg_notify_readers(void) { ++kmsg_notifications; }
struct task_struct *userland_schedule_from_frame(struct trap_frame *frame)
{ (void)frame; ++frame_entries; return NULL; }
struct task_struct *userland_schedule_from_timer(struct trap_frame *frame)
{ ++timer_entries; timer_pic_eois = eois; timer_apic_eois = apic_eois;
  return userland_schedule_from_frame(frame); }
void smp_release_aps(void) {}
uint32_t smp_current_cpu(void) { return fixture_cpu; }
void sched_on_cpu_tick(void) { ++local_ticks; }
void smp_membarrier_poll(void) {}
bool sched_current_cpu_needs_resched(void) { return resched_pending; }
bool kthread_runnable(void) { return kthread_ready; }
/* The retained-stack engine is covered separately; this boundary verifies
 * only acknowledged kernel timer/reschedule returns reach its hook. */
bool kthread_preempt(struct trap_frame *frame)
{
    assert(frame && !(frame->cs&3));
    assert(frame->vector==0x20 || frame->vector==0x40 || frame->vector==0x42);
    if(frame->vector==0x20)assert(eois);else assert(apic_eois);
    if (frame->vector == SMP_RESCHEDULE_VECTOR) ++kernel_resched_hooks;
    return false;
}

int main(void)
{
    struct trap_frame frame = {.vector = 0x21, .cs = 0x8};
    assert(irq_dispatch(&frame) == NULL);
    assert(keyboard_irqs == 1 && eois == 1 && apic_eois == 1 && !irq_depth);
    /* Late reschedule IPIs acknowledge the LAPIC but do not take the writer
     * again without work. Check for a request published as EOI is issued. */
    unsigned saved_pic = eois, saved_apic = apic_eois;
    unsigned saved_frames = frame_entries, saved_timers = timer_entries;
    frame.vector = SMP_RESCHEDULE_VECTOR;
    assert(irq_dispatch(&frame) == NULL);
    assert(eois == saved_pic && apic_eois == saved_apic + 1);
    assert(frame_entries == saved_frames && timer_entries == saved_timers &&
           kernel_resched_hooks == 1);
    frame.cs = 0x23;
    assert(irq_dispatch(&frame) == NULL);
    assert(eois == saved_pic && apic_eois == saved_apic + 2);
    assert(frame_entries == saved_frames && timer_entries == saved_timers);
    resched_at_ack = true;
    assert(irq_dispatch(&frame) == NULL);
    assert(!resched_at_ack && eois == saved_pic && apic_eois == saved_apic + 3);
    assert(frame_entries == saved_frames + 1 && timer_entries == saved_timers);
    resched_pending = false;
    kthread_ready = true;
    assert(irq_dispatch(&frame) == NULL);
    assert(eois == saved_pic && apic_eois == saved_apic + 4);
    assert(frame_entries == saved_frames + 2 && timer_entries == saved_timers);
    kthread_ready = false;
    frame.vector = 0x40; frame.cs = 0x8; fixture_cpu = 0;
    saved_timers = timer_entries;
    assert(irq_dispatch(&frame) == NULL && local_ticks == 1);
    assert(!global_ticks && timer_entries == saved_timers);
    frame.cs = 0x23;
    assert(irq_dispatch(&frame) == NULL && local_ticks == 2);
    fixture_cpu = 1;
    assert(irq_dispatch(&frame) == NULL && local_ticks == 3);
    assert(!global_ticks && !kmsg_notifications && timer_entries == saved_timers + 2);
    fixture_cpu = 0; frame.vector = 0x20;
    assert(irq_dispatch(&frame) == NULL && global_ticks == 1);
    assert(kmsg_notifications == 1 && !irq_depth);
    puts("PASS local preemption on BSP/AP: no extra public clock ticks");
    puts("PASS IRQ1: dispatch to the registered IRQ and acknowledge PIC and LAPIC");
    puts("PASS reschedule IRQ: LAPIC EOI, no stale scheduling, fresh and bound work, kernel return");
    return 0;
}
