/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/bitmap.h>
#include <linux/compiler.h>
#include <linux/sched/rt.h>
#include <linux/sysctl.h>
#include <linux/init.h>
#include <linux/mutex.h>

int sched_rr_timeslice = RR_TIMESLICE;
int sysctl_sched_rt_period = 1000000;
int sysctl_sched_rt_runtime = 950000;

struct rt_prio_array {
    DECLARE_BITMAP(bitmap, MAX_RT_PRIO + 1);
    struct list_head queue[MAX_RT_PRIO];
};

struct rt_rq {
    struct rt_prio_array active;
    unsigned int rt_nr_running;
    unsigned int cpu;
    u64 rt_time;
    u64 period_start;
    bool rt_throttled;
};

static struct rt_rq rt_runqueues[SMP_MAX_CPUS];

void init_rt_rq(unsigned int cpu)
{
    struct rt_rq *rq = &rt_runqueues[cpu];
    *rq = (struct rt_rq){ .cpu = cpu };
    for (int i = 0; i < MAX_RT_PRIO; ++i) INIT_LIST_HEAD(&rq->active.queue[i]);
    set_bit(MAX_RT_PRIO, rq->active.bitmap);
}

static void replenish_rt_runtime(struct rt_rq *rq, u64 now)
{
    u64 period = sysctl_sched_rt_period;
    if (!rq->period_start || now < rq->period_start) rq->period_start = now;
    if (now - rq->period_start >= period) {
        rq->period_start += (now - rq->period_start) / period * period;
        rq->rt_time = 0;
        rq->rt_throttled = false;
    }
}

void dequeue_task_rt(struct task_struct *task)
{
    struct sched_rt_entity *rt = &task->rt;
    if (!rt->on_rq) return;
    struct rt_rq *rq = rt->rt_rq;
    list_del_init(&rt->run_list);
    if (list_empty(&rq->active.queue[task->prio])) clear_bit(task->prio, rq->active.bitmap);
    --rq->rt_nr_running;
    rt->rt_rq = NULL;
    rt->on_list = rt->on_rq = 0;
}

static void enqueue_task_rt(struct task_struct *task, unsigned int cpu, bool head)
{
    struct rt_rq *rq = &rt_runqueues[cpu];
    struct sched_rt_entity *rt = &task->rt;
    struct list_head *queue = &rq->active.queue[task->prio];
    if (head) list_add(&rt->run_list, queue);
    else list_add_tail(&rt->run_list, queue);
    set_bit(task->prio, rq->active.bitmap);
    ++rq->rt_nr_running;
    rt->rt_rq = rq;
    rt->on_list = rt->on_rq = 1;
}

/* Change queue membership before making the new priority visible to a picker.
 * A demoted FIFO thread keeps precedence over peers of its new priority. */
void sched_change_prio(struct task_struct *task, int prio)
{
    int prev = task->prio;
    if (prev == prio) return;
    struct rt_rq *rq = task->rt.rt_rq;
    if (rq) dequeue_task_rt(task);
    if (rt_prio(prio) && task->fair.queued) sched_fair_detach(task);
    WRITE_ONCE(task->prio, prio);
    if (rq && rt_prio(prio)) enqueue_task_rt(task, rq->cpu, prev < prio);
    if (task->kind == TASK_KIND_USER) sched_request_reschedule_all_online();
}

/* Called with the run queue and the beneficiary's pi_lock held. */
void rt_mutex_setprio(struct task_struct *task, struct task_struct *donor)
{
    int prio = task->normal_prio;
    if (donor && donor->prio < prio) prio = donor->prio;
    task->pi_top_task = donor;
    sched_change_prio(task, prio);
}

static unsigned int select_task_rq_rt(struct task_struct *task)
{
    unsigned int cpus = smp_cpu_count() ?: 1;
    unsigned int target = SCHED_CPU_NONE, load = UINT32_MAX;
    int lowest = -1;
    for (unsigned int cpu = 0; cpu < cpus && cpu < SMP_MAX_CPUS; ++cpu) {
        if (!smp_cpu_online(cpu) || !task_cpu_allowed(task, cpu)) continue;
        struct rt_rq *rq = &rt_runqueues[cpu];
        int prio = find_first_bit(rq->active.bitmap, MAX_RT_PRIO);
        if (prio > lowest || (prio == lowest && (rq->rt_nr_running < load ||
            (rq->rt_nr_running == load && task->last_cpu == cpu)))) {
            lowest = prio;
            target = cpu;
            load = rq->rt_nr_running;
        }
    }
    return target;
}

void sched_rt_sync_task(struct task_struct *task, bool runnable)
{
    struct rt_rq *rq = task->rt.rt_rq;
    if (!runnable) {
        dequeue_task_rt(task);
        return;
    }
    if (rq && (task->running_cpu != SCHED_CPU_NONE ? task->running_cpu == rq->cpu :
               smp_cpu_online(rq->cpu) && task_cpu_allowed(task, rq->cpu))) return;
    if (rq) dequeue_task_rt(task);
    unsigned int cpu = task->running_cpu == SCHED_CPU_NONE ? select_task_rq_rt(task) : task->running_cpu;
    if (cpu != SCHED_CPU_NONE) enqueue_task_rt(task, cpu, false);
}

void yield_task_rt(struct task_struct *task)
{
    struct rt_rq *rq = task->rt.rt_rq;
    if (rq) list_move_tail(&task->rt.run_list, &rq->active.queue[task->prio]);
}

void sched_rt_account(unsigned int cpu, struct task_struct *task, u64 start, u64 now)
{
    struct rt_rq *rq = &rt_runqueues[cpu];
    replenish_rt_runtime(rq, now);
    rq->rt_time += now - (start < rq->period_start ? rq->period_start : start);
    if (sysctl_sched_rt_runtime >= 0 && rq->rt_time >= (u64)sysctl_sched_rt_runtime)
        rq->rt_throttled = true;
    if (task->policy != SCHED_RR) return;
    u64 ticks = now / (1000000 / HZ) - start / (1000000 / HZ);
    if (ticks >= task->rt.time_slice) {
        task->rt.time_slice = sched_rr_timeslice;
        yield_task_rt(task);
    } else {
        task->rt.time_slice -= ticks;
    }
}

static struct task_struct *pick_rt_task(struct rt_rq *rq, unsigned int cpu, int ceiling)
{
    unsigned long prio;
    for_each_set_bit(prio, rq->active.bitmap, (unsigned int)ceiling) {
        struct sched_rt_entity *rt;
        list_for_each_entry(rt, &rq->active.queue[prio], run_list) {
            struct task_struct *task = container_of(rt, struct task_struct, rt);
            if (task->running_cpu != SCHED_CPU_NONE && task->running_cpu != cpu) continue;
            if (!task_cpu_allowed(task, cpu)) continue;
            if (rt_runqueues[cpu].rt_throttled && task->prio >= task->normal_prio) continue;
            return task;
        }
    }
    return NULL;
}

struct task_struct *pick_next_task_rt(unsigned int cpu, u64 *refill)
{
    struct rt_rq *rq = &rt_runqueues[cpu];
    replenish_rt_runtime(rq, fair_now());
    if (rq->rt_throttled && rq->period_start + sysctl_sched_rt_period < *refill)
        *refill = rq->period_start + sysctl_sched_rt_period;
    struct task_struct *next = pick_rt_task(rq, cpu, MAX_RT_PRIO);
    unsigned int nr = smp_cpu_count();
    for (unsigned int other = 0; other < nr && other < SMP_MAX_CPUS; ++other) {
        if (cpu == other || !rt_runqueues[other].rt_nr_running) continue;
        struct task_struct *p = pick_rt_task(&rt_runqueues[other], cpu, next ? next->prio : MAX_RT_PRIO);
        if (p) next = p;
    }
    if (next && next->rt.rt_rq != rq) {
        dequeue_task_rt(next);
        enqueue_task_rt(next, cpu, false);
    }
    return next;
}

#ifdef CONFIG_PROC_SYSCTL
static DEFINE_MUTEX(sched_rt_mutex);
static int sysctl_sched_rr_timeslice = 100;

static int sched_rt_handler(const struct ctl_table *table, int write, void *buf,
                            size_t *len, loff_t *pos)
{
    mutex_lock(&sched_rt_mutex);
    struct ctl_table tmp = *table;
    int value = *(int *)table->data;
    tmp.data = &value;
    int ret = proc_dointvec_minmax(&tmp, write, buf, len, pos);
    if (!ret && write) {
        if (table->data == &sysctl_sched_rt_period && value < sysctl_sched_rt_runtime) {
            ret = -EINVAL;
        } else {
            unsigned long flags;
            raw_spin_lock_irqsave(&scheduler_lock, flags);
            *(int *)table->data = value;
            for (unsigned int cpu = 0; cpu < SMP_MAX_CPUS; ++cpu) {
                struct rt_rq *rq = &rt_runqueues[cpu];
                rq->rt_throttled = sysctl_sched_rt_runtime >= 0 &&
                    rq->rt_time >= (u64)sysctl_sched_rt_runtime;
            }
            sched_request_reschedule_all_online();
            raw_spin_unlock_irqrestore(&scheduler_lock, flags);
        }
    }
    mutex_unlock(&sched_rt_mutex);
    return ret;
}

static int sched_rr_handler(const struct ctl_table *table, int write, void *buf,
                            size_t *len, loff_t *pos)
{
    mutex_lock(&sched_rt_mutex);
    int ret = proc_dointvec(table, write, buf, len, pos);
    if (!ret && write) {
        unsigned long flags;
        raw_spin_lock_irqsave(&scheduler_lock, flags);
        sched_rr_timeslice = sysctl_sched_rr_timeslice <= 0 ?
                             RR_TIMESLICE : msecs_to_jiffies(sysctl_sched_rr_timeslice);
        raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    }
    mutex_unlock(&sched_rt_mutex);
    return ret;
}

static struct ctl_table sched_rt_sysctls[] = {
    { .procname = "sched_rt_period_us", .data = &sysctl_sched_rt_period, .maxlen = sizeof(int),
      .mode = 0644, .proc_handler = sched_rt_handler, .extra1 = SYSCTL_ONE, .extra2 = SYSCTL_INT_MAX },
    { .procname = "sched_rt_runtime_us", .data = &sysctl_sched_rt_runtime, .maxlen = sizeof(int),
      .mode = 0644, .proc_handler = sched_rt_handler, .extra1 = SYSCTL_NEG_ONE, .extra2 = &sysctl_sched_rt_period },
    { .procname = "sched_rr_timeslice_ms", .data = &sysctl_sched_rr_timeslice, .maxlen = sizeof(int),
      .mode = 0644, .proc_handler = sched_rr_handler },
};

static int __init sched_rt_sysctl_init(void)
{
    register_sysctl_init("kernel", sched_rt_sysctls);
    return 0;
}
late_initcall(sched_rt_sysctl_init);
#endif
