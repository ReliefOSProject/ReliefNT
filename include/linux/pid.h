/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_PID_H
#define RELIEFNT_LINUX_PID_H
#include <linux/sched.h>
#include <linux/refcount.h>
#include <linux/threads.h>

#define RESERVED_PIDS 300
extern int pid_max, pid_max_min, pid_max_max;

enum pid_type { PIDTYPE_PID, PIDTYPE_TGID, PIDTYPE_PGID, PIDTYPE_SID, PIDTYPE_MAX };
struct upid {
    int nr;
    struct pid_namespace *ns;
};

/* The namespace chain belongs to the innermost reference. Detached PID
 * objects preserve their original numbers but no longer resolve to a task. */
struct pid {
    refcount_t count;
    unsigned int level;
    struct task_struct *task;
    uint64_t pidfd_inode, pidfd_files;
    struct upid numbers[PID_NAMESPACE_MAX_LEVEL + 1];
};

static inline struct pid *get_pid(struct pid *pid)
{
    if (pid)
        refcount_inc(&pid->count);
    return pid;
}
void put_pid(struct pid *pid);
static inline int pid_nr(const struct pid *pid) { return pid ? pid->numbers[0].nr : 0; }
static inline struct pid_namespace *ns_of_pid(const struct pid *pid)
{
    return pid ? pid->numbers[pid->level].ns : NULL;
}
static inline int pid_nr_ns(const struct pid *pid, const struct pid_namespace *ns)
{
    unsigned int level = ns ? ns->level : 0;
    if (!pid || level > pid->level || pid->numbers[level].ns != ns)
        return 0;
    return pid->numbers[level].nr;
}
static inline int pid_vnr(const struct pid *pid)
{
    return pid_nr_ns(pid, task_active_pid_ns(sched_current_task()));
}
static inline struct pid *task_pid(const struct task_struct *task)
{
    return task ? task->identity_token : NULL;
}
struct pid *task_tgid(const struct task_struct *task);
struct pid *get_task_pid(struct task_struct *task, enum pid_type type);
struct task_struct *pid_task(struct pid *pid, enum pid_type type);
struct pid *find_pid_ns(int nr, struct pid_namespace *ns);
struct pid *find_vpid(int nr);
struct pid *find_get_pid(int nr);
#endif
