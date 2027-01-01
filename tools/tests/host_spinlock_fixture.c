/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdlib.h>
#include <linux/rwlock.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>

_Thread_local unsigned long test_irq_flags = 1UL << 9;
static _Thread_local unsigned int preempt_depth;

void preempt_count_add(int value)
{
    assert(value > 0);
    preempt_depth += value;
}

void preempt_count_sub(int value)
{
    assert(value > 0 && preempt_depth >= (unsigned int)value);
    preempt_depth -= value;
}

unsigned int preempt_count(void)
{
    return preempt_depth;
}

void queued_spin_lock_slowpath(struct qspinlock *lock, u32 value)
{
    /* Fixtures using this boundary run kernel operations on one host thread. */
    (void)lock;
    (void)value;
    abort();
}

void smp_membarrier_poll(void)
{
    /* A single host thread cannot wait for another CPU's barrier. */
    abort();
}

void queued_read_lock_slowpath(struct qrwlock *lock)
{
    (void)lock;
    abort();
}

void queued_write_lock_slowpath(struct qrwlock *lock)
{
    (void)lock;
    abort();
}

void down_read(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) >= 0);
    atomic_inc(&sem->count);
}

void up_read(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) > 0);
    atomic_dec(&sem->count);
}

void down_write(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) == 0);
    atomic_set(&sem->count, -1);
}

void up_write(struct rw_semaphore *sem)
{
    assert(atomic_read(&sem->count) == -1);
    atomic_set(&sem->count, 0);
}
