/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/rwsem.h>
#include <linux/errno.h>
#include <linux/export.h>

/* A negative count belongs to a single writer. Stop admitting readers
 * while a writer waits for the current batch to drain. */
int down_read_trylock(struct rw_semaphore *sem)
{
    int n = atomic_read(&sem->count);
    while (n >= 0 && n < __INT_MAX__ && !atomic_read(&sem->waiting_writers)) {
        int old = atomic_cmpxchg(&sem->count, n, n + 1);
        if (old == n) return 1;
        n = old;
    }
    return 0;
}
EXPORT_SYMBOL(down_read_trylock);

void down_read(struct rw_semaphore *sem)
{
    wait_event(sem->wait, down_read_trylock(sem));
}
EXPORT_SYMBOL(down_read);

int down_read_interruptible(struct rw_semaphore *sem)
{
    return wait_event_interruptible(sem->wait, down_read_trylock(sem)) ? -EINTR : 0;
}
EXPORT_SYMBOL(down_read_interruptible);

int down_read_killable(struct rw_semaphore *sem)
{
    return wait_event_killable(sem->wait, down_read_trylock(sem)) ? -EINTR : 0;
}
EXPORT_SYMBOL(down_read_killable);

int down_write_trylock(struct rw_semaphore *sem)
{
    return atomic_cmpxchg(&sem->count, 0, -1) == 0;
}
EXPORT_SYMBOL(down_write_trylock);

void down_write(struct rw_semaphore *sem)
{
    if (down_write_trylock(sem)) return;
    atomic_inc(&sem->waiting_writers);
    wait_event(sem->wait, down_write_trylock(sem));
    atomic_dec(&sem->waiting_writers);
}
EXPORT_SYMBOL(down_write);

int down_write_killable(struct rw_semaphore *sem)
{
    if (down_write_trylock(sem)) return 0;
    atomic_inc(&sem->waiting_writers);
    int ret = wait_event_killable(sem->wait, down_write_trylock(sem));
    if (atomic_dec_and_test(&sem->waiting_writers) && ret) wake_up_all(&sem->wait);
    return ret ? -EINTR : 0;
}
EXPORT_SYMBOL(down_write_killable);

void up_read(struct rw_semaphore *sem)
{
    if (atomic_dec_and_test(&sem->count) && wq_has_sleeper(&sem->wait)) wake_up_all(&sem->wait);
}
EXPORT_SYMBOL(up_read);

void up_write(struct rw_semaphore *sem)
{
    atomic_xchg(&sem->count, 0);
    if (wq_has_sleeper(&sem->wait)) wake_up_all(&sem->wait);
}
EXPORT_SYMBOL(up_write);

void downgrade_write(struct rw_semaphore *sem)
{
    atomic_xchg(&sem->count, 1);
    if (wq_has_sleeper(&sem->wait)) wake_up_all(&sem->wait);
}
EXPORT_SYMBOL(downgrade_write);
