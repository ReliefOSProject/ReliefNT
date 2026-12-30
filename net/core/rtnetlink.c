/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/rtnetlink.h>
#include <linux/export.h>
#include <linux/mutex.h>

static DEFINE_MUTEX(rtnl_mutex);

/** @copydoc rtnl_lock */
void rtnl_lock(void) { mutex_lock(&rtnl_mutex); }
EXPORT_SYMBOL(rtnl_lock);
int rtnl_trylock(void) { return mutex_trylock(&rtnl_mutex); }
EXPORT_SYMBOL(rtnl_trylock);
int rtnl_lock_killable(void) { return mutex_lock_killable(&rtnl_mutex); }
EXPORT_SYMBOL(rtnl_lock_killable);
int rtnl_is_locked(void) { return mutex_is_locked(&rtnl_mutex); }
EXPORT_SYMBOL(rtnl_is_locked);
void __rtnl_unlock(void) { mutex_unlock(&rtnl_mutex); }
void rtnl_unlock(void) { __rtnl_unlock(); }
EXPORT_SYMBOL(rtnl_unlock);
