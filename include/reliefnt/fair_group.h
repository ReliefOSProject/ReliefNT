/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_FAIR_GROUP_H
#define RELIEFNT_FAIR_GROUP_H

#include <reliefnt/eevdf.h>
#include <reliefnt/smp.h>

struct task_struct;
struct fair_group;

#define FAIR_GROUP_WEIGHT_DEFAULT 1024u

struct fair_group_cpu {
    struct eevdf_queue queue;
    struct eevdf_entity entity;
    struct eevdf_node node;
    struct fair_group *group;
};

/** @brief One CPU controller's scheduling state, serialized by scheduler_lock. */
struct fair_group {
    struct fair_group *parent;
    uint32_t shares;
    uint32_t cpu_count;
    struct fair_group_cpu cpus[];
};

/** @brief Resolve the task's effective CPU controller under scheduler_lock. */
struct fair_group *cgroup2_fair_group(const struct task_struct *task) __attribute__((weak));

/** @brief Move a queued task to its current CPU controller under scheduler_lock. */
void sched_fair_reparent(struct task_struct *task) __attribute__((weak));

/** @brief Remove a task's queue entry before releasing its membership pin. */
void sched_fair_detach(struct task_struct *task) __attribute__((weak));

/** @brief Update a CPU controller's shares under scheduler_lock. */
void sched_fair_group_reweight(struct fair_group *group, uint32_t shares) __attribute__((weak));
#endif
