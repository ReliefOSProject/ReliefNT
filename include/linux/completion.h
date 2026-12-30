/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_COMPLETION_H
#define RELIEFNT_LINUX_COMPLETION_H
#include <linux/swait.h>

struct completion {
    unsigned int done;
    struct swait_queue_head wait;
};
#define COMPLETION_INITIALIZER(name) { .done = 0, \
    .wait = __SWAIT_QUEUE_HEAD_INITIALIZER((name).wait) }
#define COMPLETION_INITIALIZER_ONSTACK(name) COMPLETION_INITIALIZER(name)
#define DECLARE_COMPLETION(name) struct completion name = COMPLETION_INITIALIZER(name)
#define DECLARE_COMPLETION_ONSTACK(name) DECLARE_COMPLETION(name)

/** @brief Initialize private storage before publishing to producers or waiters. */
static inline void init_completion(struct completion *x)
{
    x->done = 0;
    init_swait_queue_head(&x->wait);
}
/** @brief Drop old credits after synchronizing all previous waiters. */
static inline void reinit_completion(struct completion *x) { x->done = 0; }
void complete(struct completion *x);
void complete_all(struct completion *x);
bool try_wait_for_completion(struct completion *x);
bool completion_done(struct completion *x);
void wait_for_completion(struct completion *x);
unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout);
int wait_for_completion_state(struct completion *x, unsigned int state);
int wait_for_completion_interruptible(struct completion *x);
int wait_for_completion_killable(struct completion *x);
long wait_for_completion_interruptible_timeout(struct completion *x, unsigned long timeout);
long wait_for_completion_killable_timeout(struct completion *x, unsigned long timeout);
#endif
