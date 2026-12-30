/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_MNT_NAMESPACE_H
#define _LINUX_MNT_NAMESPACE_H
#include <linux/ns_common.h>
#include <linux/rbtree_types.h>

struct mnt_namespace {
    struct ns_common ns;
    struct mount *root, *mount_list;
    struct rb_root mounts;
    struct user_namespace *user_ns;
    struct rb_node mnt_ns_tree_node;
    u64 seq;
    bool anon;
    unsigned int nr_mounts;
    u64 mount_generation;
    void (*release)(struct mnt_namespace *);
};

static inline bool is_anon_ns(const struct mnt_namespace *ns) { return ns && ns->anon; }

/** @brief Pin the mount tree independently of any path inside it. */
static inline void get_mnt_ns(struct mnt_namespace *ns)
{
    if (ns) refcount_inc(&ns->ns.count);
}
/** @brief Release the last reference outside scheduler and module locks. */
void put_mnt_ns(struct mnt_namespace *ns);
struct ns_common *from_mnt_ns(struct mnt_namespace *ns);
/** @brief Publish a fully constructed mount tree under a new monotonic namespace ID. */
void mnt_ns_tree_add(struct mnt_namespace *ns);
/** @brief Retire a namespace before dropping its inode identity. */
void mnt_ns_tree_remove(struct mnt_namespace *ns);
/** @brief Pin an active namespace by its permanent ID. The caller checks visibility. */
struct mnt_namespace *lookup_mnt_ns(u64 id);
/** @brief Return a referenced visible neighbor in namespace ID order. */
struct mnt_namespace *__lookup_next_mnt_ns(struct mnt_namespace *ns, bool previous);
static inline struct mnt_namespace *lookup_next_mnt_ns(struct mnt_namespace *ns)
{
    return __lookup_next_mnt_ns(ns, false);
}
static inline struct mnt_namespace *lookup_prev_mnt_ns(struct mnt_namespace *ns)
{
    return __lookup_next_mnt_ns(ns, true);
}
#endif
