/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RTNETLINK_H
#define _LINUX_RTNETLINK_H
#include <uapi/linux/rtnetlink.h>
#include <linux/rcupdate.h>

/** @brief Serialize changes to the network device topology. */
void rtnl_lock(void);
void rtnl_unlock(void);
int rtnl_trylock(void);
int rtnl_is_locked(void);
int rtnl_lock_killable(void);
void __rtnl_unlock(void);
#define rtnl_dereference(p) rcu_dereference_protected(p, rtnl_is_locked())
#define rtnl_dereference_check(p, c) rcu_dereference_check(p, rtnl_is_locked() || (c))
#endif
