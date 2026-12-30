/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SYSCTL_H
#define _LINUX_SYSCTL_H
#include <linux/array_size.h>
#include <linux/rcupdate.h>
#include <linux/rbtree_types.h>
#include <linux/uidgid.h>
#include <linux/wait.h>

struct ctl_table;
struct ctl_table_root;
struct ctl_table_set;
struct ctl_table_header;
struct ctl_dir;
struct completion;

extern const int sysctl_vals[];
extern const unsigned long sysctl_long_vals[];
#define SYSCTL_ZERO           ((void *)&sysctl_vals[0])
#define SYSCTL_ONE            ((void *)&sysctl_vals[1])
#define SYSCTL_TWO            ((void *)&sysctl_vals[2])
#define SYSCTL_THREE          ((void *)&sysctl_vals[3])
#define SYSCTL_FOUR           ((void *)&sysctl_vals[4])
#define SYSCTL_ONE_HUNDRED    ((void *)&sysctl_vals[5])
#define SYSCTL_TWO_HUNDRED    ((void *)&sysctl_vals[6])
#define SYSCTL_ONE_THOUSAND   ((void *)&sysctl_vals[7])
#define SYSCTL_THREE_THOUSAND ((void *)&sysctl_vals[8])
#define SYSCTL_INT_MAX        ((void *)&sysctl_vals[9])
#define SYSCTL_MAXOLDUID      ((void *)&sysctl_vals[10])
#define SYSCTL_NEG_ONE        ((void *)&sysctl_vals[11])
#define SYSCTL_LONG_ZERO      ((void *)&sysctl_long_vals[0])
#define SYSCTL_LONG_ONE       ((void *)&sysctl_long_vals[1])
#define SYSCTL_LONG_MAX       ((void *)&sysctl_long_vals[2])

typedef int proc_handler(const struct ctl_table *, int, void *, size_t *, loff_t *);
extern proc_handler proc_dostring, proc_dobool, proc_dointvec, proc_douintvec;
extern proc_handler proc_dointvec_minmax, proc_douintvec_minmax, proc_dou8vec_minmax;
extern proc_handler proc_dointvec_jiffies, proc_dointvec_ms_jiffies, proc_dointvec_ms_jiffies_minmax;
extern proc_handler proc_dointvec_userhz_jiffies, proc_doulongvec_minmax;
extern proc_handler proc_doulongvec_ms_jiffies_minmax, proc_do_large_bitmap;

struct ctl_table_poll {
    atomic_t event;
    wait_queue_head_t wait;
};
static inline void *proc_sys_poll_event(struct ctl_table_poll *poll)
{
    return (void *)(unsigned long)atomic_read(&poll->event);
}
#define __CTL_TABLE_POLL_INITIALIZER(name) { .event = ATOMIC_INIT(0), \
    .wait = __WAIT_QUEUE_HEAD_INITIALIZER((name).wait) }
#define DEFINE_CTL_TABLE_POLL(name) struct ctl_table_poll name = __CTL_TABLE_POLL_INITIALIZER(name)

/** @brief One /proc/sys entry. The registrant owns the table and its data. */
struct ctl_table {
    const char *procname;
    void *data;
    int maxlen;
    umode_t mode;
    proc_handler *proc_handler;
    struct ctl_table_poll *poll;
    void *extra1, *extra2;
};

struct ctl_node {
    struct rb_node node;
    struct ctl_table_header *header;
};

struct ctl_table_header {
    union {
        struct {
            struct ctl_table *ctl_table;
            int ctl_table_size;
            int used, count, nreg;
        };
        struct rcu_head rcu;
    };
    struct completion *unregistering;
    const struct ctl_table *ctl_table_arg;
    struct ctl_table_root *root;
    struct ctl_table_set *set;
    struct ctl_dir *parent;
    struct ctl_node *node;
    struct hlist_head inodes;
    enum { SYSCTL_TABLE_TYPE_DEFAULT, SYSCTL_TABLE_TYPE_PERMANENTLY_EMPTY } type;
};

struct ctl_dir {
    struct ctl_table_header header;
    struct rb_root root;
};

struct ctl_table_set {
    int (*is_seen)(struct ctl_table_set *);
    struct ctl_dir dir;
};

struct ctl_table_root {
    struct ctl_table_set default_set;
    struct ctl_table_set *(*lookup)(struct ctl_table_root *root);
    void (*set_ownership)(struct ctl_table_header *head, kuid_t *uid, kgid_t *gid);
    int (*permissions)(struct ctl_table_header *head, const struct ctl_table *table);
};

void proc_sys_poll_notify(struct ctl_table_poll *poll);
void setup_sysctl_set(struct ctl_table_set *set, struct ctl_table_root *root,
                      int (*is_seen)(struct ctl_table_set *));
void retire_sysctl_set(struct ctl_table_set *set);
int sysctl_init_bases(void);
struct ctl_table_header *__register_sysctl_table(struct ctl_table_set *set, const char *path,
                                                 struct ctl_table *table, size_t size);
struct ctl_table_header *register_sysctl_sz(const char *path, struct ctl_table *table, size_t size);
#define register_sysctl(path, table) register_sysctl_sz(path, table, ARRAY_SIZE(table))
void __register_sysctl_init(const char *path, struct ctl_table *table, const char *name, size_t size);
#define register_sysctl_init(path, table) __register_sysctl_init(path, table, #table, ARRAY_SIZE(table))
struct ctl_table_header *register_sysctl_mount_point(const char *path);
void unregister_sysctl_table(struct ctl_table_header *head);
#endif
