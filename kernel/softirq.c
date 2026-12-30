/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/interrupt.h>
#include <linux/irq_work.h>
#include <linux/irqflags.h>
#include <linux/kernel_stat.h>
#include <linux/smp.h>
#include <asm/processor.h>

const char *const softirq_to_name[NR_SOFTIRQS] = {
    "HI", "TIMER", "NET_TX", "NET_RX", "BLOCK", "IRQ_POLL", "TASKLET", "SCHED", "HRTIMER", "RCU",
};

struct tasklet_head {
    struct tasklet_struct *head, **tail;
};

static struct softirq_action softirq_vec[NR_SOFTIRQS];
static struct softirq_cpu {
    unsigned int pending;
    unsigned int counts[NR_SOFTIRQS];
    struct tasklet_head normal, high;
    struct irq_work wakeup;
} __attribute__((aligned(64))) softirq_cpu[NR_CPUS];

unsigned int kstat_softirqs_cpu(unsigned int irq, int cpu)
{
    if (irq >= NR_SOFTIRQS || (unsigned int)cpu >= NR_CPUS) return 0;
    return __atomic_load_n(&softirq_cpu[cpu].counts[irq], __ATOMIC_RELAXED);
}

void open_softirq(int nr, void (*action)(void))
{
    if ((unsigned int)nr < NR_SOFTIRQS) softirq_vec[nr].action = action;
}

unsigned int local_softirq_pending(void)
{
    return softirq_cpu[raw_smp_processor_id()].pending;
}

void __raise_softirq_irqoff(unsigned int nr)
{
    if (nr < NR_SOFTIRQS) softirq_cpu[raw_smp_processor_id()].pending |= BIT(nr);
}

/* The IPI causes irq_exit() to consume work raised from task context. */
static void softirq_wakeup(struct irq_work *work) { (void)work; }

void raise_softirq_irqoff(unsigned int nr)
{
    __raise_softirq_irqoff(nr);
    if (!in_interrupt()) irq_work_queue(&softirq_cpu[raw_smp_processor_id()].wakeup);
}

void raise_softirq(unsigned int nr)
{
    unsigned long flags;
    local_irq_save(flags);
    raise_softirq_irqoff(nr);
    local_irq_restore(flags);
}

/** @brief Consume a snapshot per pass. New raises survive nested hardware interrupts. */
void __do_softirq(void)
{
    struct softirq_cpu *cpu = &softirq_cpu[raw_smp_processor_id()];
    preempt_count_add(SOFTIRQ_OFFSET);
    for (unsigned int pass = 0; cpu->pending && pass < 10; ++pass) {
        unsigned int pending = cpu->pending;
        cpu->pending = 0;
        local_irq_enable();
        while (pending) {
            unsigned int bit = __builtin_ctz(pending);
            pending &= pending - 1;
            if (!softirq_vec[bit].action) continue;
            __atomic_fetch_add(&cpu->counts[bit], 1, __ATOMIC_RELAXED);
            softirq_vec[bit].action();
        }
        local_irq_disable();
    }
    /* A disabled tasklet must not cause an endless stream of self IPIs.
     * Remaining work stays pending for the next interrupt or BH enable. */
    preempt_count_sub(SOFTIRQ_OFFSET);
}

void do_softirq(void)
{
    if (in_interrupt()) return;
    unsigned long flags;
    local_irq_save(flags);
    if (local_softirq_pending()) __do_softirq();
    local_irq_restore(flags);
}
EXPORT_SYMBOL(do_softirq);

/** @copydoc local_bh_enable */
void local_bh_enable(void)
{
    unsigned long flags;
    local_irq_save(flags);
    preempt_count_sub(SOFTIRQ_DISABLE_OFFSET);
    if (!in_interrupt() && local_softirq_pending()) __do_softirq();
    local_irq_restore(flags);
}
EXPORT_SYMBOL(local_bh_enable);

void irq_enter_rcu(void) { preempt_count_add(HARDIRQ_OFFSET); }
void irq_enter(void) { irq_enter_rcu(); }
void irq_exit_rcu(void)
{
    preempt_count_sub(HARDIRQ_OFFSET);
    if (!in_interrupt() && local_softirq_pending()) __do_softirq();
}
void irq_exit(void) { irq_exit_rcu(); }

static void tasklet_enqueue(struct tasklet_struct *t, unsigned int nr)
{
    unsigned long flags;
    local_irq_save(flags);
    struct softirq_cpu *cpu = &softirq_cpu[raw_smp_processor_id()];
    struct tasklet_head *head = nr == HI_SOFTIRQ ? &cpu->high : &cpu->normal;
    t->next = NULL;
    *head->tail = t;
    head->tail = &t->next;
    raise_softirq_irqoff(nr);
    local_irq_restore(flags);
}

void __tasklet_schedule(struct tasklet_struct *t) { tasklet_enqueue(t, TASKLET_SOFTIRQ); }
EXPORT_SYMBOL(__tasklet_schedule);
void __tasklet_hi_schedule(struct tasklet_struct *t) { tasklet_enqueue(t, HI_SOFTIRQ); }
EXPORT_SYMBOL(__tasklet_hi_schedule);

static void tasklet_action_common(struct tasklet_head *head, unsigned int nr)
{
    local_irq_disable();
    struct tasklet_struct *t = head->head;
    head->head = NULL;
    head->tail = &head->head;
    local_irq_enable();
    while (t) {
        struct tasklet_struct *next = t->next;
        if (tasklet_trylock(t)) {
            if (!atomic_read(&t->count)) {
                clear_bit(TASKLET_STATE_SCHED, &t->state);
                if (t->use_callback) t->callback(t);
                else t->func(t->data);
                tasklet_unlock(t);
                t = next;
                continue;
            }
            tasklet_unlock(t);
        }
        tasklet_enqueue(t, nr);
        t = next;
    }
}

static void tasklet_action(void)
{ tasklet_action_common(&softirq_cpu[raw_smp_processor_id()].normal, TASKLET_SOFTIRQ); }
static void tasklet_hi_action(void)
{ tasklet_action_common(&softirq_cpu[raw_smp_processor_id()].high, HI_SOFTIRQ); }

void tasklet_setup(struct tasklet_struct *t, void (*callback)(struct tasklet_struct *))
{
    *t = (struct tasklet_struct){ .callback = callback, .use_callback = true };
}
EXPORT_SYMBOL(tasklet_setup);

void tasklet_init(struct tasklet_struct *t, void (*fn)(unsigned long), unsigned long data)
{
    *t = (struct tasklet_struct){ .func = fn, .data = data };
}
EXPORT_SYMBOL(tasklet_init);

void tasklet_unlock_spin_wait(struct tasklet_struct *t)
{
    while (test_bit_acquire(TASKLET_STATE_RUN, &t->state)) cpu_relax();
}
EXPORT_SYMBOL(tasklet_unlock_spin_wait);

void tasklet_kill(struct tasklet_struct *t)
{
    while (test_and_set_bit(TASKLET_STATE_SCHED, &t->state)) {
        if (!in_interrupt() && !irqs_disabled()) do_softirq();
        cpu_relax();
    }
    tasklet_unlock_wait(t);
    clear_bit_unlock(TASKLET_STATE_SCHED, &t->state);
}
EXPORT_SYMBOL(tasklet_kill);

void softirq_init(void)
{
    for (unsigned int i = 0; i < NR_CPUS; ++i) {
        struct softirq_cpu *cpu = &softirq_cpu[i];
        cpu->normal.tail = &cpu->normal.head;
        cpu->high.tail = &cpu->high.head;
        init_irq_work(&cpu->wakeup, softirq_wakeup);
    }
    open_softirq(HI_SOFTIRQ, tasklet_hi_action);
    open_softirq(TASKLET_SOFTIRQ, tasklet_action);
}
