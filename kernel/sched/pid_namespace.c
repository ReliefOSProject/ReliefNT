/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/export.h>
#include <reliefnt/pid_namespace.h>
#include <reliefnt/user_namespace.h>
#include <linux/errno.h>
#include <linux/signal.h>

#define PID_NAMESPACE_PID_MAX 4194304u

struct pid_namespace *pid_namespace_get(struct pid_namespace *namespace)
{
    if (namespace) ++namespace->references;
    return namespace;
}

void pid_namespace_put(struct pid_namespace *namespace)
{
    if (!namespace || --namespace->references) return;
    struct pid_namespace *parent = namespace->parent;
    struct user_namespace *owner = namespace->owner;
    kernel_free(namespace);
    user_namespace_put(owner);
    pid_namespace_put(parent);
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
    *namespace = (struct pid_namespace){.references = 1,
        .parent = pid_namespace_get(parent), .owner = user_namespace_get(owner),
        .level = parent ? parent->level + 1 : 1, .next_pid = 1};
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
        const struct task *task = sched_task_at(i);
        if (!task) return false;
        for (uint32_t j = 0; j < task->pid_map_count; ++j)
            if (task->pid_numbers[j].namespace == namespace &&
                task->pid_numbers[j].tid == number) return true;
    }
}

static uint32_t pid_number_allocate_locked(struct pid_namespace *namespace)
{
    for (uint32_t attempt = 0; attempt < PID_NAMESPACE_PID_MAX; ++attempt) {
        uint32_t candidate = namespace->next_pid;
        if (!candidate || candidate > PID_NAMESPACE_PID_MAX) candidate = 1;
        namespace->next_pid = candidate == PID_NAMESPACE_PID_MAX ? 1 : candidate + 1;
        if (!pid_number_in_use(namespace, candidate)) return candidate;
    }
    return 0;
}

uint32_t pid_namespace_task_nr(const struct task *task, const struct pid_namespace *viewer)
{
    if (!task) return 0;
    if (!viewer) return task->pid;
    for (uint32_t i = 0; i < task->pid_map_count; ++i)
        if (task->pid_numbers[i].namespace == viewer) return task->pid_numbers[i].tid;
    return 0;
}

uint32_t pid_namespace_tgid_nr(const struct task *task, const struct pid_namespace *viewer)
{
    if (!task) return 0;
    if (!viewer) return sched_task_tgid(task);
    for (uint32_t i = 0; i < task->pid_map_count; ++i)
        if (task->pid_numbers[i].namespace == viewer) return task->pid_numbers[i].tgid;
    return 0;
}

int pid_namespace_assign_task_locked(struct task *task, const struct task *parent,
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
    task->pid_ns = pid_namespace_get(active);
    task->pid_ns_for_children = pid_namespace_get(active);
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

void pid_namespace_unassign_task_locked(struct task *task)
{
    if (!task) return;
    for (uint32_t i = task->pid_map_count; i; --i) {
        struct task_pid_number *number = &task->pid_numbers[i - 1];
        struct pid_namespace *namespace = number->namespace;
        uint32_t next = number->tid == PID_NAMESPACE_PID_MAX ? 1 : number->tid + 1;
        if (namespace && namespace->next_pid == next) namespace->next_pid = number->tid;
        if (namespace && namespace->child_reaper_pid == task->pid)
            namespace->child_reaper_pid = 0;
        *number = (struct task_pid_number){0};
    }
    task->pid_map_count = 0;
}

uint32_t pid_namespace_parent_nr(const struct task *task, const struct pid_namespace *viewer)
{
    if (!task || !task->parent_pid) return 0;
    return pid_namespace_tgid_nr(sched_find(task->parent_pid), viewer);
}

struct task *pid_namespace_find_task(const struct pid_namespace *viewer, uint32_t number,
                                     bool include_threads)
{
    if (!number) return NULL;
    if (!viewer) {
        struct task *task = sched_find(number);
        return task && (include_threads || task->pid == sched_task_tgid(task)) ? task : NULL;
    }
    struct task *leader = NULL;
    for (uint32_t i = 0;; ++i) {
        struct task *task = sched_task_at(i);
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
    struct task *task = pid_namespace_find_task(viewer, number, include_threads);
    return task ? task->pid : 0;
}

uint32_t pid_namespace_group_nr(const struct pid_namespace *viewer, uint32_t global_group)
{
    if (!viewer) return global_group;
    struct task *task = sched_find(global_group);
    return task && task->kind == TASK_KIND_USER &&
        task->pid == sched_task_tgid(task) && task->process_group == global_group
        ? pid_namespace_tgid_nr(task, viewer) : 0;
}

void pid_namespace_shutdown(struct pid_namespace *namespace, uint32_t init_pid)
{
    if (!namespace) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&scheduler_lock, &flags);
    bool first_exit = !namespace->dead;
    namespace->dead = true;
    namespace->child_reaper_pid = 0;
    kernel_spin_unlock_irqrestore(&scheduler_lock, flags);
    if (!first_exit) return;
    for (uint32_t i = 0;; ++i) {
        struct task *task = sched_task_at(i);
        if (!task) break;
        if (!task->pid || task->pid == init_pid || task->kind != TASK_KIND_USER ||
            task->state == TASK_EXITED || !pid_namespace_task_nr(task, namespace)) continue;
        (void)sched_signal_user_process(sched_task_tgid(task), LINUX_SIGKILL);
    }
}

uint32_t pid_namespace_group_global(const struct pid_namespace *viewer, uint32_t number)
{
    if (!viewer) return number;
    struct task *task = pid_namespace_find_task(viewer, number, false);
    return task && task->process_group == sched_task_tgid(task) ? task->process_group : 0;
}

int sched_task_pid_namespace_unshare(struct task *task, struct user_namespace *owner)
{
    if (!task) return -LINUX_EINVAL;
    if (!task_ns_capable(task, task->user_ns, CAP_SYS_ADMIN)) return -LINUX_EPERM;
    struct pid_namespace *namespace = NULL;
    int rc = pid_namespace_create(task->pid_ns, owner, &namespace);
    if (rc) return rc;
    struct pid_namespace *old = task->pid_ns_for_children;
    task->pid_ns_for_children = namespace;
    pid_namespace_put(old);
    return 0;
}

int sched_task_pid_namespace_join(struct task *task, struct pid_namespace *namespace)
{
    if (!task || !namespace || !pid_namespace_is_descendant(namespace, task->pid_ns))
        return -LINUX_EINVAL;
    struct pid_namespace *old = task->pid_ns_for_children;
    task->pid_ns_for_children = pid_namespace_get(namespace);
    pid_namespace_put(old);
    return 0;
}

EXPORT_SYMBOL(pid_namespace_task_nr);
EXPORT_SYMBOL(pid_namespace_tgid_nr);
EXPORT_SYMBOL(pid_namespace_parent_nr);
