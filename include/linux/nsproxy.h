/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_NSPROXY_H
#define _LINUX_NSPROXY_H
#include <linux/refcount.h>

/** @brief Namespace references shared by tasks until clone, unshare or setns. */
struct nsproxy {
    refcount_t count;
    struct uts_namespace *uts_ns;
    struct ipc_namespace *ipc_ns;
    struct mnt_namespace *mnt_ns;
    struct pid_namespace *pid_ns_for_children;
    struct net *net_ns;
    struct time_namespace *time_ns, *time_ns_for_children;
    struct cgroup_namespace *cgroup_ns;
};

struct task_struct;
struct task_fs_paths;
struct user_namespace;
extern struct nsproxy init_nsproxy;

/** @brief Prepare all namespace references before publishing a new task view. */
struct nsproxy *create_new_namespaces(unsigned long flags, struct task_struct *task,
                                      struct user_namespace *user_ns, struct task_fs_paths *paths);
int copy_namespaces(unsigned long flags, struct task_struct *task);
void switch_task_namespaces(struct task_struct *task, struct nsproxy *new);
void exit_task_namespaces(struct task_struct *task);
void free_nsproxy(struct nsproxy *ns);
static inline void get_nsproxy(struct nsproxy *ns) { refcount_inc(&ns->count); }
static inline void put_nsproxy(struct nsproxy *ns)
{
    if (ns && refcount_dec_and_test(&ns->count)) free_nsproxy(ns);
}

struct nsset {
    unsigned int flags;
    struct nsproxy *nsproxy;
    struct fs_struct *fs;
    const struct cred *cred;
};
#endif
