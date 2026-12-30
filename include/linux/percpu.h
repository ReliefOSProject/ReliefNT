/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PERCPU_H
#define _LINUX_PERCPU_H
#include <linux/preempt.h>
#include <linux/slab.h>
#include <linux/smp.h>
#ifndef __percpu
#define __percpu
#endif

/* Keep typed storage for the full possible CPU set, including allocations
 * made while only the boot CPU is running. */
#define DECLARE_PER_CPU(type, name) extern type name[NR_CPUS]
#define DEFINE_PER_CPU(type, name) type name[NR_CPUS]
#define per_cpu(var, cpu) ((var)[(cpu)])
#define per_cpu_ptr(ptr, cpu) ((ptr) + (cpu))
#define raw_cpu_ptr(ptr) per_cpu_ptr((ptr), raw_smp_processor_id())
#define this_cpu_ptr(ptr) per_cpu_ptr((ptr), smp_processor_id())
#define get_cpu_ptr(ptr) ({ preempt_disable(); this_cpu_ptr(ptr); })
#define put_cpu_ptr(ptr) do { (void)(ptr); preempt_enable(); } while (0)
#define get_cpu_var(var) (*get_cpu_ptr(&(var)[0]))
#define put_cpu_var(var) put_cpu_ptr(&(var)[0])
#define alloc_percpu_gfp(type, gfp) ((type __percpu *)kcalloc(NR_CPUS, sizeof(type), (gfp)))
#define alloc_percpu(type) alloc_percpu_gfp(type, GFP_KERNEL)
static inline void free_percpu(void __percpu *ptr) { kfree(ptr); }
#endif
