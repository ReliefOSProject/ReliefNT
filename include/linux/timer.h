/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_TIMER_H
#define _LINUX_TIMER_H
#include <linux/timer_types.h>
#include <linux/list.h>
#include <linux/jiffies.h>

#if !defined(__KERNEL__) && defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <time.h>
#define timer_delete reliefnt_host_timer_delete
#endif

#define TIMER_CPUMASK 0x0003FFFF
#define TIMER_MIGRATING 0x00040000
#define TIMER_DEFERRABLE 0x00080000
#define TIMER_PINNED 0x00100000
#define TIMER_IRQSAFE 0x00200000
#define TIMER_INIT_FLAGS (TIMER_DEFERRABLE | TIMER_PINNED | TIMER_IRQSAFE)
#define __TIMER_INITIALIZER(fn, fl) { .function = (fn), .flags = (fl) }
#define DEFINE_TIMER(name, fn) struct timer_list name = __TIMER_INITIALIZER(fn, 0)
struct lock_class_key;
void init_timer_key(struct timer_list *timer, void (*fn)(struct timer_list *),
                    unsigned int flags, const char *name, struct lock_class_key *key);
#define timer_setup(timer, fn, flags) init_timer_key(timer, fn, flags, #timer, NULL)
#define timer_setup_on_stack(timer, fn, flags) timer_setup(timer, fn, flags)
static inline void destroy_timer_on_stack(struct timer_list *timer) { (void)timer; }
#define from_timer(var, t, member) container_of(t, __typeof__(*(var)), member)
static inline int timer_pending(const struct timer_list *timer)
{
    return !hlist_unhashed_lockless(&timer->entry);
}
void add_timer(struct timer_list *timer);
int mod_timer(struct timer_list *timer, unsigned long expires);
int mod_timer_pending(struct timer_list *timer, unsigned long expires);
int timer_reduce(struct timer_list *timer, unsigned long expires);
int try_to_del_timer_sync(struct timer_list *timer);
int timer_delete(struct timer_list *timer);
int timer_delete_sync(struct timer_list *timer);
int timer_shutdown(struct timer_list *timer);
int timer_shutdown_sync(struct timer_list *timer);
static inline int del_timer(struct timer_list *timer) { return timer_delete(timer); }
static inline int del_timer_sync(struct timer_list *timer) { return timer_delete_sync(timer); }
void run_local_timers(void);
#endif
