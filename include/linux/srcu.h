/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SRCU_H
#define _LINUX_SRCU_H
#include <linux/mutex.h>
#include <linux/rcupdate.h>

struct srcu_struct {
    unsigned long srcu_idx;
    unsigned long srcu_lock_nesting[2];
    struct mutex srcu_gp_mutex;
    wait_queue_head_t srcu_wq;
};

#define __SRCU_STRUCT_INIT(name) { \
    .srcu_gp_mutex = __MUTEX_INITIALIZER((name).srcu_gp_mutex), \
    .srcu_wq = __WAIT_QUEUE_HEAD_INITIALIZER((name).srcu_wq) }
#define DEFINE_SRCU(name) struct srcu_struct name = __SRCU_STRUCT_INIT(name)
#define DEFINE_STATIC_SRCU(name) static DEFINE_SRCU(name)
#define srcu_dereference(p, ssp) rcu_dereference(p)
#define srcu_dereference_check(p, ssp, cond) rcu_dereference_check(p, cond)
int init_srcu_struct(struct srcu_struct *ssp);
void cleanup_srcu_struct(struct srcu_struct *ssp);
int srcu_read_lock(struct srcu_struct *ssp);
void srcu_read_unlock(struct srcu_struct *ssp, int idx);
void synchronize_srcu(struct srcu_struct *ssp);
void synchronize_srcu_expedited(struct srcu_struct *ssp);
#endif
