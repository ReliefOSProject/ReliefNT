/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SEQLOCK_H
#define _LINUX_SEQLOCK_H
#include <linux/spinlock.h>
#include <asm/processor.h>

typedef struct seqcount { unsigned int sequence; } seqcount_t;
typedef struct { seqcount_t seqcount; spinlock_t lock; } seqlock_t;
#define SEQCNT_ZERO(name) { .sequence = 0 }
#define __SEQLOCK_UNLOCKED(name) { .seqcount = SEQCNT_ZERO(name), .lock = __SPIN_LOCK_UNLOCKED(name) }
#define DEFINE_SEQLOCK(name) seqlock_t name = __SEQLOCK_UNLOCKED(name)
static inline void seqcount_init(seqcount_t *s) { s->sequence = 0; }
static inline void seqlock_init(seqlock_t *s)
{
    spin_lock_init(&s->lock);
    seqcount_init(&s->seqcount);
}

/** @brief Readers retry if a serialized writer overlapped the snapshot. */
static inline unsigned int read_seqcount_begin(const seqcount_t *s)
{
    unsigned int start;
    while ((start = __atomic_load_n(&s->sequence, __ATOMIC_ACQUIRE)) & 1) cpu_relax();
    return start;
}
static inline bool read_seqcount_retry(const seqcount_t *s, unsigned int start)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&s->sequence, __ATOMIC_RELAXED) != start;
}
static inline void write_seqcount_begin(seqcount_t *s)
{
    __atomic_add_fetch(&s->sequence, 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}
static inline void write_seqcount_end(seqcount_t *s)
{
    __atomic_add_fetch(&s->sequence, 1, __ATOMIC_RELEASE);
}
static inline unsigned int read_seqbegin(const seqlock_t *s)
{
    return read_seqcount_begin(&s->seqcount);
}
static inline bool read_seqretry(const seqlock_t *s, unsigned int start)
{
    return read_seqcount_retry(&s->seqcount, start);
}
static inline void write_seqlock(seqlock_t *s)
{
    spin_lock(&s->lock);
    write_seqcount_begin(&s->seqcount);
}
static inline void write_sequnlock(seqlock_t *s)
{
    write_seqcount_end(&s->seqcount);
    spin_unlock(&s->lock);
}
#define write_seqlock_irqsave(s, f) do { spin_lock_irqsave(&(s)->lock, f); \
                                         write_seqcount_begin(&(s)->seqcount); } while (0)
#define write_sequnlock_irqrestore(s, f) do { write_seqcount_end(&(s)->seqcount); \
                                              spin_unlock_irqrestore(&(s)->lock, f); } while (0)
#endif
