/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_RCUPDATE_H
#define __LINUX_RCUPDATE_H
#include <linux/types.h>

#ifndef __rcu
#define __rcu
#endif
void rcu_read_lock(void);
void rcu_read_unlock(void);
int rcu_read_lock_held(void);
void synchronize_rcu(void);
void call_rcu(struct rcu_head *head, rcu_callback_t func);
void kvfree_call_rcu(struct rcu_head *head, void *ptr);
void rcu_barrier(void);

#define rcu_assign_pointer(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELEASE)
#define RCU_INIT_POINTER(p, v) __atomic_store_n(&(p), (v), __ATOMIC_RELAXED)
#define RCU_INITIALIZER(v) (v)
#define rcu_access_pointer(p) __atomic_load_n(&(p), __ATOMIC_RELAXED)
#define rcu_dereference(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define rcu_dereference_raw(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define rcu_dereference_protected(p, cond) (p)
#define rcu_dereference_check(p, cond) rcu_dereference(p)
#define rcu_replace_pointer(p, v, cond) ({ \
    __typeof__(p) __previous = rcu_dereference_protected(p, cond); \
    rcu_assign_pointer(p, v); \
    __previous; \
})
#define kfree_rcu(obj, member) do { \
    __typeof__(obj) __object = (obj); \
    _Static_assert(offsetof(__typeof__(*__object), member) < 4096, "RCU member offset"); \
    if (__object) kvfree_call_rcu(&__object->member, __object); \
} while (0)
#define kvfree_rcu(obj, member) kfree_rcu(obj, member)
#define kfree_rcu_mightsleep(p) kvfree_call_rcu(NULL, (p))
#define kvfree_rcu_mightsleep(p) kfree_rcu_mightsleep(p)
#endif
