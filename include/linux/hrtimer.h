/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_HRTIMER_H
#define _LINUX_HRTIMER_H
#include <linux/jiffies.h>
#include <linux/timerqueue.h>
#include <linux/spinlock.h>

enum hrtimer_mode {
    HRTIMER_MODE_ABS = 0,
    HRTIMER_MODE_REL = 1,
    HRTIMER_MODE_PINNED = 2,
    HRTIMER_MODE_SOFT = 4,
    HRTIMER_MODE_HARD = 8,
    HRTIMER_MODE_ABS_PINNED = 2, HRTIMER_MODE_REL_PINNED = 3,
    HRTIMER_MODE_ABS_SOFT = 4, HRTIMER_MODE_REL_SOFT = 5,
    HRTIMER_MODE_ABS_PINNED_SOFT = 6, HRTIMER_MODE_REL_PINNED_SOFT = 7,
    HRTIMER_MODE_ABS_HARD = 8, HRTIMER_MODE_REL_HARD = 9,
    HRTIMER_MODE_ABS_PINNED_HARD = 10, HRTIMER_MODE_REL_PINNED_HARD = 11,
};
enum hrtimer_restart { HRTIMER_NORESTART, HRTIMER_RESTART };
#define HRTIMER_STATE_INACTIVE 0x00
#define HRTIMER_STATE_ENQUEUED 0x01
#define LOW_RES_NSEC (NSEC_PER_SEC / HZ)
#define hrtimer_resolution ((unsigned int)LOW_RES_NSEC)

struct hrtimer {
    struct timerqueue_node node;
    ktime_t _softexpires;
    enum hrtimer_restart (*function)(struct hrtimer *);
    struct hrtimer_clock_base *base;
    u8 state, is_rel, is_soft, is_hard;
};

struct hrtimer_clock_base {
    int index;
    int clockid;
    struct hrtimer *running;
    struct timerqueue_head active;
    ktime_t (*get_time)(void);
    ktime_t offset;
};

/** @brief Initialize a stopped timer. Set function before the first start. */
void hrtimer_init(struct hrtimer *timer, int clock, enum hrtimer_mode mode);
static inline void hrtimer_init_on_stack(struct hrtimer *timer, int clock, enum hrtimer_mode mode)
{
    hrtimer_init(timer, clock, mode);
}
static inline void destroy_hrtimer_on_stack(struct hrtimer *timer) { (void)timer; }
void hrtimer_start_range_ns(struct hrtimer *timer, ktime_t tim, u64 delta_ns,
                            enum hrtimer_mode mode);
int hrtimer_try_to_cancel(struct hrtimer *timer);
int hrtimer_cancel(struct hrtimer *timer);
bool hrtimer_active(const struct hrtimer *timer);
u64 hrtimer_forward(struct hrtimer *timer, ktime_t now, ktime_t interval);
void hrtimer_run_queues(void);

static inline bool hrtimer_is_queued(const struct hrtimer *timer)
{
    return __atomic_load_n(&timer->state, __ATOMIC_ACQUIRE) & HRTIMER_STATE_ENQUEUED;
}
static inline int hrtimer_callback_running(struct hrtimer *timer)
{
    return __atomic_load_n(&timer->base->running, __ATOMIC_ACQUIRE) == timer;
}
static inline void hrtimer_set_expires(struct hrtimer *timer, ktime_t when)
{
    timer->_softexpires = timer->node.expires = when;
}
static inline void hrtimer_set_expires_range_ns(struct hrtimer *timer, ktime_t when, u64 slack)
{
    timer->_softexpires = when;
    timer->node.expires = slack > (u64)KTIME_MAX || when > KTIME_MAX - (s64)slack ?
                          KTIME_MAX : when + (s64)slack;
}
static inline ktime_t hrtimer_get_expires(const struct hrtimer *timer)
{
    return timer->node.expires;
}
static inline ktime_t hrtimer_get_softexpires(const struct hrtimer *timer)
{
    return timer->_softexpires;
}
static inline s64 hrtimer_get_expires_ns(const struct hrtimer *timer)
{
    return ktime_to_ns(hrtimer_get_expires(timer));
}
static inline void hrtimer_add_expires_ns(struct hrtimer *timer, u64 ns)
{
    timer->_softexpires += ns;
    timer->node.expires += ns;
}
static inline void hrtimer_add_expires(struct hrtimer *timer, ktime_t delta)
{
    hrtimer_add_expires_ns(timer, delta);
}
static inline ktime_t hrtimer_cb_get_time(struct hrtimer *timer)
{
    return timer->base->get_time();
}
static inline ktime_t hrtimer_get_remaining(const struct hrtimer *timer)
{
    return timer->node.expires - timer->base->get_time();
}
static inline void hrtimer_start(struct hrtimer *timer, ktime_t when, enum hrtimer_mode mode)
{
    hrtimer_start_range_ns(timer, when, 0, mode);
}
static inline void hrtimer_start_expires(struct hrtimer *timer, enum hrtimer_mode mode)
{
    hrtimer_start_range_ns(timer, timer->_softexpires,
                           timer->node.expires - timer->_softexpires, mode);
}
static inline void hrtimer_restart(struct hrtimer *timer)
{
    hrtimer_start_expires(timer, HRTIMER_MODE_ABS);
}
static inline u64 hrtimer_forward_now(struct hrtimer *timer, ktime_t interval)
{
    return hrtimer_forward(timer, hrtimer_cb_get_time(timer), interval);
}
#endif
