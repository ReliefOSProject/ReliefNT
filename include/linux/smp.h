/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SMP_H
#define _LINUX_SMP_H
#include <reliefnt/smp.h>
#include <linux/preempt.h>
#define get_cpu() ({ preempt_disable(); smp_processor_id(); })
#define put_cpu() preempt_enable()

void smp_send_stop(void);
#define NR_CPUS SMP_MAX_CPUS
static inline unsigned int raw_smp_processor_id(void) { return smp_current_cpu(); }
#define smp_processor_id() raw_smp_processor_id()
static inline unsigned int num_possible_cpus(void)
{
    unsigned int count = smp_cpu_count();
    return count ? count : 1;
}
#define nr_cpu_ids num_possible_cpus()
#define for_each_possible_cpu(cpu) for ((cpu) = 0; (cpu) < nr_cpu_ids; ++(cpu))
static inline bool cpu_online(unsigned int cpu) { return smp_cpu_online(cpu); }
static inline unsigned int num_online_cpus(void)
{
    unsigned int cpu, count = 0;
    for_each_possible_cpu(cpu)
        count += cpu_online(cpu);
    return count;
}
#endif
