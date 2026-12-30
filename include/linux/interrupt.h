/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_INTERRUPT_H
#define _LINUX_INTERRUPT_H
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/bottom_half.h>
#include <linux/container_of.h>
#include <linux/irqreturn.h>
#include <linux/irqnr.h>
struct seq_file;
int show_interrupts(struct seq_file *p, void *v);
int arch_show_interrupts(struct seq_file *p, int prec);
#include <linux/hardirq.h>
#include <linux/types.h>
#include <linux/cpumask.h>

#define IRQF_TRIGGER_NONE  0x00000000
#define IRQF_TRIGGER_RISING  0x00000001
#define IRQF_TRIGGER_FALLING 0x00000002
#define IRQF_TRIGGER_HIGH    0x00000004
#define IRQF_TRIGGER_LOW     0x00000008
#define IRQF_TRIGGER_MASK    0x0000000f
#define IRQF_NO_AUTOEN       0x00080000
#define IRQF_PROBE_SHARED  0x00000100
#define __IRQF_TIMER       0x00000200
#define IRQF_PERCPU        0x00000400
#define IRQF_IRQPOLL       0x00001000
#define IRQF_FORCE_RESUME  0x00008000
#define IRQF_EARLY_RESUME  0x00020000
#define IRQF_COND_SUSPEND  0x00040000
#define IRQF_NO_DEBUG      0x00100000
#define IRQF_TIMER         (__IRQF_TIMER | IRQF_NO_SUSPEND | IRQF_NO_THREAD)
#define IRQF_SHARED        0x00000080
#define IRQF_NOBALANCING   0x00000800
#define IRQF_ONESHOT       0x00002000
#define IRQF_NO_SUSPEND    0x00004000
#define IRQF_NO_THREAD     0x00010000
#define IRQF_COND_ONESHOT  0x00200000

#define IRQ_AFFINITY_MAX_SETS 4
struct irq_affinity {
    unsigned int pre_vectors, post_vectors, nr_sets;
    unsigned int set_size[IRQ_AFFINITY_MAX_SETS];
    void (*calc_sets)(struct irq_affinity *, unsigned int);
    void *priv;
};
struct irq_affinity_desc {
    struct cpumask mask;
    unsigned int is_managed:1;
};
int irq_set_affinity(unsigned int irq, const struct cpumask *mask);
int __irq_apply_affinity_hint(unsigned int irq, const struct cpumask *mask, bool setaffinity);
static inline int irq_update_affinity_hint(unsigned int irq, const struct cpumask *mask)
{
    return __irq_apply_affinity_hint(irq, mask, false);
}
static inline int irq_set_affinity_and_hint(unsigned int irq, const struct cpumask *mask)
{
    return __irq_apply_affinity_hint(irq, mask, true);
}
static inline int irq_set_affinity_hint(unsigned int irq, const struct cpumask *mask)
{
    return irq_set_affinity_and_hint(irq, mask);
}
int irq_force_affinity(unsigned int irq, const struct cpumask *mask);
int irq_can_set_affinity(unsigned int irq);
struct irq_affinity_desc *irq_create_affinity_masks(unsigned int nvecs, struct irq_affinity *affd);
unsigned int irq_calc_affinity_vectors(unsigned int minvec, unsigned int maxvec,
                                       const struct irq_affinity *affd);

typedef irqreturn_t (*irq_handler_t)(int, void *);
struct irqaction {
    irq_handler_t handler;
    void *dev_id;
    struct irqaction *next;
    irq_handler_t thread_fn;
    struct task_struct *thread;
    unsigned int irq;
    unsigned int flags;
    unsigned long thread_flags, thread_mask;
    const char *name;
    struct proc_dir_entry *dir;
};
void irq_wake_thread(unsigned int irq, void *dev_id);
int request_threaded_irq(unsigned int irq, irq_handler_t handler, irq_handler_t thread_fn,
                         unsigned long flags, const char *name, void *dev);
static inline int request_irq(unsigned int irq, irq_handler_t handler, unsigned long flags,
                              const char *name, void *dev)
{
    return request_threaded_irq(irq, handler, NULL, flags | IRQF_COND_ONESHOT, name, dev);
}
const void *free_irq(unsigned int irq, void *dev_id);
bool disable_hardirq(unsigned int irq);
void disable_irq_nosync(unsigned int irq);
void disable_irq(unsigned int irq);
void enable_irq(unsigned int irq);

struct device;
int devm_request_threaded_irq(struct device *dev, unsigned int irq, irq_handler_t handler,
                              irq_handler_t thread_fn, unsigned long flags,
                              const char *name, void *dev_id);
static inline int devm_request_irq(struct device *dev, unsigned int irq, irq_handler_t handler,
                                   unsigned long flags, const char *name, void *dev_id)
{
    return devm_request_threaded_irq(dev, irq, handler, NULL, flags | IRQF_COND_ONESHOT,
                                     name, dev_id);
}
void devm_free_irq(struct device *dev, unsigned int irq, void *dev_id);

enum {
    HI_SOFTIRQ, TIMER_SOFTIRQ, NET_TX_SOFTIRQ, NET_RX_SOFTIRQ, BLOCK_SOFTIRQ,
    IRQ_POLL_SOFTIRQ, TASKLET_SOFTIRQ, SCHED_SOFTIRQ, HRTIMER_SOFTIRQ, RCU_SOFTIRQ,
    NR_SOFTIRQS,
};

struct softirq_action { void (*action)(void); };
extern const char *const softirq_to_name[NR_SOFTIRQS];
void softirq_init(void);
void open_softirq(int nr, void (*action)(void));
void __raise_softirq_irqoff(unsigned int nr);
void raise_softirq_irqoff(unsigned int nr);
void raise_softirq(unsigned int nr);
unsigned int local_softirq_pending(void);
void __do_softirq(void);
void do_softirq(void);

struct tasklet_struct {
    struct tasklet_struct *next;
    unsigned long state;
    atomic_t count;
    bool use_callback;
    union {
        void (*func)(unsigned long data);
        void (*callback)(struct tasklet_struct *);
    };
    unsigned long data;
};
enum { TASKLET_STATE_SCHED, TASKLET_STATE_RUN };

#define DECLARE_TASKLET(name, fn) \
    struct tasklet_struct name = { .use_callback = true, .callback = (fn) }
#define DECLARE_TASKLET_DISABLED(name, fn) \
    struct tasklet_struct name = { .count = ATOMIC_INIT(1), .use_callback = true, .callback = (fn) }
#define DECLARE_TASKLET_OLD(name, fn) struct tasklet_struct name = { .func = (fn) }
#define DECLARE_TASKLET_DISABLED_OLD(name, fn) \
    struct tasklet_struct name = { .count = ATOMIC_INIT(1), .func = (fn) }
#define from_tasklet(var, t, member) container_of(t, typeof(*(var)), member)

void tasklet_setup(struct tasklet_struct *t, void (*callback)(struct tasklet_struct *));
void tasklet_init(struct tasklet_struct *t, void (*fn)(unsigned long), unsigned long data);
void __tasklet_schedule(struct tasklet_struct *t);
void __tasklet_hi_schedule(struct tasklet_struct *t);
void tasklet_kill(struct tasklet_struct *t);
void tasklet_unlock_spin_wait(struct tasklet_struct *t);
static inline void tasklet_unlock_wait(struct tasklet_struct *t) { tasklet_unlock_spin_wait(t); }
static inline bool tasklet_trylock(struct tasklet_struct *t)
{ return !test_and_set_bit_lock(TASKLET_STATE_RUN, &t->state); }
static inline void tasklet_unlock(struct tasklet_struct *t)
{ clear_bit_unlock(TASKLET_STATE_RUN, &t->state); }
static inline void tasklet_schedule(struct tasklet_struct *t)
{ if (!test_and_set_bit(TASKLET_STATE_SCHED, &t->state)) __tasklet_schedule(t); }
static inline void tasklet_hi_schedule(struct tasklet_struct *t)
{ if (!test_and_set_bit(TASKLET_STATE_SCHED, &t->state)) __tasklet_hi_schedule(t); }
static inline void tasklet_disable_nosync(struct tasklet_struct *t)
{ atomic_inc(&t->count); __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline void tasklet_disable_in_atomic(struct tasklet_struct *t)
{ tasklet_disable_nosync(t); tasklet_unlock_spin_wait(t); }
static inline void tasklet_disable(struct tasklet_struct *t)
{ tasklet_disable_nosync(t); tasklet_unlock_wait(t); }
static inline void tasklet_enable(struct tasklet_struct *t)
{ __atomic_thread_fence(__ATOMIC_RELEASE); atomic_dec(&t->count); }
#endif
