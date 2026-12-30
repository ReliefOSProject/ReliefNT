/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PROC_NS_H
#define _LINUX_PROC_NS_H
#include <linux/ns_common.h>

struct path;
struct file;
extern const struct dentry_operations ns_dentry_operations;
struct nsset;
struct task_struct;

/** @brief Bind a namespace type to proc and setns operations. */
struct proc_ns_operations {
    const char *name, *real_ns_name;
    int type;
    struct ns_common *(*get)(struct task_struct *);
    void (*put)(struct ns_common *);
    int (*install)(struct nsset *, struct ns_common *);
    struct user_namespace *(*owner)(struct ns_common *);
    struct ns_common *(*get_parent)(struct ns_common *);
};

extern const struct proc_ns_operations utsns_operations, netns_operations, mntns_operations;
extern const struct proc_ns_operations userns_operations, ipcns_operations, cgroupns_operations;
extern const struct proc_ns_operations pidns_operations, pidns_for_children_operations;
struct ns_common *ns_get_owner(struct ns_common *ns);
#define get_proc_ns(inode) ((struct ns_common *)(inode)->i_private)

/** @brief Pin the task's namespace in a path, or fail if it no longer exists. */
int ns_get_path(struct path *path, struct task_struct *task, const struct proc_ns_operations *ops);
typedef struct ns_common *ns_get_path_helper_t(void *);
/** @brief Transfer the callback's reference into the returned path. */
int ns_get_path_cb(struct path *path, ns_get_path_helper_t get, void *data);
/** @brief Return the full link length, even when the output buffer is too short. */
int ns_get_name(char *buf, size_t size, struct task_struct *task, const struct proc_ns_operations *ops);
/** @brief Compare a namespace to a userspace stat identity. */
bool ns_match(const struct ns_common *ns, dev_t dev, ino_t ino);
/** @brief Consume one namespace reference to create a close-on-exec descriptor. */
int open_namespace(struct ns_common *ns);
/** @brief Open a namespace resolved by an ownership or ancestry operation. */
int open_related_ns(struct ns_common *ns, struct ns_common *(*get_ns)(struct ns_common *));
/** @brief Check the file operations before dereferencing get_proc_ns(). */
bool proc_ns_file(const struct file *file);

enum {
    PROC_IPC_INIT_INO = 0xefffffffU,
    PROC_UTS_INIT_INO = 0xeffffffeU,
    PROC_USER_INIT_INO = 0xeffffffdU,
    PROC_PID_INIT_INO = 0xeffffffcU,
    PROC_CGROUP_INIT_INO = 0xeffffffbU,
    PROC_TIME_INIT_INO = 0xeffffffaU,
};

/** @brief Assign a proc inode outside the static namespace range. */
int proc_alloc_inum(unsigned int *inum);
/** @brief Return an inode number after the last namespace reference. */
void proc_free_inum(unsigned int inum);
static inline int ns_alloc_inum(struct ns_common *ns)
{
    ns->stashed = NULL;
    return proc_alloc_inum(&ns->inum);
}
static inline void ns_free_inum(struct ns_common *ns) { proc_free_inum(ns->inum); }
#endif
