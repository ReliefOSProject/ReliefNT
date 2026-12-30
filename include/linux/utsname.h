/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_UTSNAME_H
#define _LINUX_UTSNAME_H
#include <uapi/linux/utsname.h>
#include <linux/ns_common.h>
#include <linux/rwsem.h>

enum uts_proc {
    UTS_PROC_ARCH, UTS_PROC_OSTYPE, UTS_PROC_OSRELEASE,
    UTS_PROC_VERSION, UTS_PROC_HOSTNAME, UTS_PROC_DOMAINNAME,
};

struct uts_namespace {
    struct new_utsname name;
    struct user_namespace *user_ns;
    struct ucounts *ucounts;
    struct ns_common ns;
};
extern struct uts_namespace init_uts_ns;
extern struct rw_semaphore uts_sem;

/** @brief Access this task's identity while holding uts_sem. */
struct new_utsname *utsname(void);
static inline struct new_utsname *init_utsname(void) { return &init_uts_ns.name; }
/** @brief Acquire the original namespace or clone its identity for CLONE_NEWUTS. */
struct uts_namespace *copy_utsname(unsigned long flags, struct user_namespace *owner,
                                   struct uts_namespace *old);
/** @brief Free an unreferenced UTS namespace. */
void free_uts_ns(struct uts_namespace *ns);
static inline void get_uts_ns(struct uts_namespace *ns)
{
    if (ns) refcount_inc(&ns->ns.count);
}
static inline void put_uts_ns(struct uts_namespace *ns)
{
    if (ns && refcount_dec_and_test(&ns->ns.count)) free_uts_ns(ns);
}
#ifdef CONFIG_PROC_SYSCTL
/** @brief Wake processes polling for an updated UTS field. */
void uts_proc_notify(enum uts_proc proc);
#else
static inline void uts_proc_notify(enum uts_proc proc) { (void)proc; }
#endif
#endif
