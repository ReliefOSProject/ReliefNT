/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/proc_ns.h>
#include <linux/spinlock.h>
#include "internal.h"
#include <reliefnt/export.h>
#include <linux/pid_namespace.h>
#include <linux/user_namespace.h>
#include <linux/errno.h>
#include <linux/signal.h>
#include <linux/reboot.h>
#include <reliefnt/userland.h>

#include <linux/pid.h>

struct pid_namespace *get_pid_ns(struct pid_namespace *namespace)
{
    if (namespace) refcount_inc(&namespace->ns.count);
    return namespace;
}

void put_pid_ns(struct pid_namespace *namespace)
{
    if (!namespace || !refcount_dec_and_test(&namespace->ns.count)) return;
    ns_free_inum(&namespace->ns);
    struct pid_namespace *parent = namespace->parent;
    struct user_namespace *owner = namespace->user_ns;
    kernel_free(namespace);
    put_user_ns(owner);
    put_pid_ns(parent);
}

int pid_namespace_create(struct pid_namespace *parent, struct user_namespace *owner,
                         struct pid_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    if (parent && parent->level >= PID_NAMESPACE_MAX_LEVEL) return -LINUX_ENOSPC;
    for (const struct pid_namespace *ancestor = parent; ancestor; ancestor = ancestor->parent)
        if (ancestor->dead) return -LINUX_ENOMEM;
    struct pid_namespace *namespace = kernel_malloc(sizeof(*namespace));
    if (!namespace) return -LINUX_ENOMEM;
    *namespace = (struct pid_namespace){.ns = { .count = REFCOUNT_INIT(1), .ops = &pidns_operations },
        .parent = get_pid_ns(parent), .user_ns = get_user_ns(owner),
        .level = parent ? parent->level + 1 : 1, .next_pid = 1};
    int rc = ns_alloc_inum(&namespace->ns);
    if (rc) { put_pid_ns(namespace); return rc; }
    *out = namespace;
    return 0;
}

bool pid_namespace_is_descendant(const struct pid_namespace *namespace,
                                 const struct pid_namespace *ancestor)
{
    if (!ancestor) return true;
    for (const struct pid_namespace *current = namespace; current; current = current->parent)
        if (current == ancestor) return true;
    return false;
}

static bool pid_number_in_use(const struct pid_namespace *namespace, uint32_t number)
{
    for (uint32_t i = 0;; ++i) {
        const struct task_struct *task = sched_task_at(i);
        if (!task) return false;
        for (uint32_t j = 0; j < task->pid_map_count; ++j)
            if (task->pid_numbers[j].namespace == namespace &&
                task->pid_numbers[j].tid == number) return true;
    }
}

static uint32_t pid_number_allocate_locked(struct pid_namespace *namespace)
{
    uint32_t upper = READ_ONCE(pid_max);
    uint32_t lower = namespace->next_pid > RESERVED_PIDS ? RESERVED_PIDS : 1;
    for (uint32_t attempt = lower; attempt < upper; ++attempt) {
        if (namespace->next_pid >= upper || !namespace->next_pid)
            namespace->next_pid = lower;
        uint32_t candidate = namespace->next_pid++;
        if (!pid_number_in_use(namespace, candidate)) return candidate;
    }
    return 0;
}

uint32_t pid_namespace_task_nr(const struct task_struct *task, const struct pid_namespace *viewer)
{
    if (!task) return 0;
    if (!viewer) return task->pid;
    for (uint32_t i = 0; i < task->pid_map_count; ++i)
        if (task->pid_numbers[i].namespace == viewer) return task->pid_numbers[i].tid;
    return 0;
}

uint32_t pid_namespace_tgid_nr(const struct task_struct *task, const struct pid_namespace *viewer)
{
    if (!task) return 0;
    if (!viewer) return sched_task_tgid(task);
    for (uint32_t i = 0; i < task->pid_map_count; ++i)
        if (task->pid_numbers[i].namespace == viewer) return task->pid_numbers[i].tgid;
    return 0;
}

int pid_namespace_assign_task_locked(struct task_struct *task, const struct task_struct *parent,
                                     struct pid_namespace *active, bool thread)
{
    if (!task || (thread && (!parent || active != parent->pid_ns))) return -LINUX_EINVAL;
    for (struct pid_namespace *namespace = active; namespace; namespace = namespace->parent)
        if (namespace->dead) return -LINUX_ENOMEM;
    struct pid_namespace *chain[PID_NAMESPACE_MAX_LEVEL];
    uint32_t count = 0;
    for (struct pid_namespace *namespace = active; namespace; namespace = namespace->parent) {
        if (count == PID_NAMESPACE_MAX_LEVEL) return -LINUX_ENOSPC;
        chain[count++] = namespace;
    }
    task->pid_ns = get_pid_ns(active);
    task->pid_map_count = 0;
    for (uint32_t i = count; i; --i) {
        struct pid_namespace *namespace = chain[i - 1];
        uint32_t number = pid_number_allocate_locked(namespace);
        if (!number) return -LINUX_ENOSPC;
        uint32_t tgid = thread ? pid_namespace_tgid_nr(parent, namespace) : number;
        if (!tgid) return -LINUX_EINVAL;
        task->pid_numbers[task->pid_map_count++] = (struct task_pid_number){
            .namespace = namespace, .tid = number, .tgid = tgid};
    }
    if (!thread) {
        for (uint32_t i = 0; i < task->pid_map_count; ++i)
            if (task->pid_numbers[i].tid == 1 &&
                !task->pid_numbers[i].namespace->child_reaper_pid)
                task->pid_numbers[i].namespace->child_reaper_pid = task->pid;
    }
    return 0;
}

void pid_namespace_unassign_task_locked(struct task_struct *task)
{
    if (!task) return;
    for (uint32_t i = task->pid_map_count; i; --i) {
        struct task_pid_number *number = &task->pid_numbers[i - 1];
        struct pid_namespace *namespace = number->namespace;
        uint32_t next = number->tid + 1;
        if (namespace && namespace->next_pid == next) namespace->next_pid = number->tid;
        if (namespace && namespace->child_reaper_pid == task->pid)
            namespace->child_reaper_pid = 0;
        *number = (struct task_pid_number){0};
    }
    task->pid_map_count = 0;
}

uint32_t pid_namespace_parent_nr(const struct task_struct *task, const struct pid_namespace *viewer)
{
    if (!task || !task->parent_pid) return 0;
    return pid_namespace_tgid_nr(sched_find(task->parent_pid), viewer);
}

struct task_struct *pid_namespace_find_task(const struct pid_namespace *viewer, uint32_t number,
                                     bool include_threads)
{
    if (!number) return NULL;
    if (!viewer) {
        struct task_struct *task = sched_find(number);
        return task && (include_threads || task->pid == sched_task_tgid(task)) ? task : NULL;
    }
    struct task_struct *leader = NULL;
    for (uint32_t i = 0;; ++i) {
        struct task_struct *task = sched_task_at(i);
        if (!task) break;
        if (!task->pid) continue;
        uint32_t visible = include_threads ? pid_namespace_task_nr(task, viewer) :
            pid_namespace_tgid_nr(task, viewer);
        if (visible != number) continue;
        if (task->pid == sched_task_tgid(task)) return task;
        if (!leader) leader = task;
    }
    return include_threads ? leader : NULL;
}

uint32_t pid_namespace_translate_pid(const struct pid_namespace *viewer, uint32_t number,
                                     bool include_threads)
{
    struct task_struct *task = pid_namespace_find_task(viewer, number, include_threads);
    return task ? task->pid : 0;
}

uint32_t pid_namespace_group_nr(const struct pid_namespace *viewer, uint32_t global_group)
{
    if (!viewer) return global_group;
    struct task_struct *task = sched_find(global_group);
    return task && task->kind == TASK_KIND_USER &&
        task->pid == sched_task_tgid(task) && task->process_group == global_group
        ? pid_namespace_tgid_nr(task, viewer) : 0;
}

/** @brief A nested reboot kills the namespace init, leaving the host running. */
int reboot_pid_ns(struct pid_namespace *pid_ns, int cmd)
{
    if (!pid_ns || pid_ns == &init_pid_ns) return 0;
    int signo;
    switch ((unsigned int)cmd) {
    case LINUX_REBOOT_CMD_RESTART:
    case LINUX_REBOOT_CMD_RESTART2:
        signo = SIGHUP;
        break;
    case LINUX_REBOOT_CMD_HALT:
    case LINUX_REBOOT_CMD_POWER_OFF:
        signo = SIGINT;
        break;
    default:
        return -EINVAL;
    }

    unsigned long flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    uint32_t init = pid_ns->child_reaper_pid;
    pid_ns->reboot = signo;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (init) sched_signal_user_process(init, LINUX_SIGKILL);
    userland_process_exit(0);
    return 0;
}

void pid_namespace_shutdown(struct pid_namespace *namespace, uint32_t init_pid)
{
    if (!namespace) return;
    uint64_t flags;
    raw_spin_lock_irqsave(&scheduler_lock, flags);
    bool first_exit = !namespace->dead;
    namespace->dead = true;
    namespace->child_reaper_pid = 0;
    raw_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (!first_exit) return;
    for (uint32_t i = 0;; ++i) {
        struct task_struct *task = sched_task_at(i);
        if (!task) break;
        if (!task->pid || task->pid == init_pid || task->kind != TASK_KIND_USER ||
            task->state == TASK_EXITED || !pid_namespace_task_nr(task, namespace)) continue;
        (void)sched_signal_user_process(sched_task_tgid(task), LINUX_SIGKILL);
    }
}

uint32_t pid_namespace_group_global(const struct pid_namespace *viewer, uint32_t number)
{
    if (!viewer) return number;
    struct task_struct *task = pid_namespace_find_task(viewer, number, false);
    return task && task->process_group == sched_task_tgid(task) ? task->process_group : 0;
}

EXPORT_SYMBOL(pid_namespace_task_nr);
EXPORT_SYMBOL(pid_namespace_tgid_nr);
EXPORT_SYMBOL(pid_namespace_parent_nr);
