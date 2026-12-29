/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_CRED_TYPES_H
#define RELIEFNT_LINUX_CRED_TYPES_H
#include <linux/capability.h>
#include <linux/uidgid.h>
#include <linux/refcount.h>

struct group_info {
    refcount_t usage;
    int ngroups;
    kgid_t gid[];
};

/* The live view overlays the scheduler's scalar fields. A reference obtained
 * from get_cred() always points at an independently owned, immutable snapshot. */
struct cred {
    struct user_namespace *user_ns;
    kuid_t uid;
    kgid_t gid;
    kuid_t euid;
    kgid_t egid;
    kuid_t suid;
    kgid_t sgid;
    kuid_t fsuid;
    kgid_t fsgid;
    struct group_info *group_info;
    kernel_cap_t cap_effective, cap_permitted, cap_inheritable, cap_bset, cap_ambient;
    unsigned int securebits;
    refcount_t usage;
};

struct group_info *groups_alloc(int gidsetsize);
void groups_free(struct group_info *groups);
void groups_sort(struct group_info *groups);
int groups_search(const struct group_info *groups, kgid_t gid);
static inline struct group_info *get_group_info(struct group_info *groups)
{
    if (groups) refcount_inc(&groups->usage);
    return groups;
}
static inline void put_group_info(struct group_info *groups)
{
    if (groups && refcount_dec_and_test(&groups->usage)) groups_free(groups);
}
#endif
