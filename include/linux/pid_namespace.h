/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PID_NAMESPACE_H
#define _LINUX_PID_NAMESPACE_H

#include <linux/ns_common.h>
#include <stdbool.h>
#include <stdint.h>

#define PID_NAMESPACE_MAX_LEVEL 32u

struct task_struct;
struct user_namespace;

/** @brief A task's local TID and TGID at one level of the PID hierarchy. */
struct task_pid_number {
    struct pid_namespace *namespace;
    uint32_t tid;
    uint32_t tgid;
};

/** @brief Refcounted PID namespace. NULL represents the initial namespace. */
extern struct pid_namespace init_pid_ns;
struct pid_namespace {
    struct ns_common ns;
    struct pid_namespace *parent;
    struct user_namespace *user_ns;
    uint32_t level;
    uint32_t next_pid;
    uint32_t child_reaper_pid;
    int reboot;
    bool dead;
};

struct pid_namespace *get_pid_ns(struct pid_namespace *namespace);
void put_pid_ns(struct pid_namespace *namespace);
int pid_namespace_create(struct pid_namespace *parent, struct user_namespace *owner,
                         struct pid_namespace **out);
bool pid_namespace_is_descendant(const struct pid_namespace *namespace,
                                 const struct pid_namespace *ancestor);

/** @brief Assign namespace-visible IDs to a fresh task while scheduler_lock is held. */
int pid_namespace_assign_task_locked(struct task_struct *task, const struct task_struct *parent,
                                     struct pid_namespace *active, bool thread);
void pid_namespace_unassign_task_locked(struct task_struct *task);
uint32_t pid_namespace_task_nr(const struct task_struct *task, const struct pid_namespace *viewer);
uint32_t pid_namespace_tgid_nr(const struct task_struct *task, const struct pid_namespace *viewer);
uint32_t pid_namespace_parent_nr(const struct task_struct *task, const struct pid_namespace *viewer);
uint32_t pid_namespace_translate_pid(const struct pid_namespace *viewer, uint32_t nr,
                                     bool include_threads);
struct task_struct *pid_namespace_find_task(const struct pid_namespace *viewer, uint32_t nr,
                                     bool include_threads);
uint32_t pid_namespace_group_nr(const struct pid_namespace *viewer, uint32_t global_group);
uint32_t pid_namespace_group_global(const struct pid_namespace *viewer, uint32_t nr);
/** @brief Mark an exited namespace init and deliver SIGKILL to its members. */
int reboot_pid_ns(struct pid_namespace *pid_ns, int cmd);
void pid_namespace_shutdown(struct pid_namespace *namespace, uint32_t init_pid);

#endif
