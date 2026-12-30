/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RWSEM_H
#define _LINUX_RWSEM_H
#include <linux/atomic.h>
#include <linux/wait.h>

struct rw_semaphore {
    atomic_t count;
    atomic_t waiting_writers;
    wait_queue_head_t wait;
};
#define __RWSEM_INITIALIZER(name) { .count = ATOMIC_INIT(0), .waiting_writers = ATOMIC_INIT(0), \
                                    .wait = __WAIT_QUEUE_HEAD_INITIALIZER((name).wait) }
#define DECLARE_RWSEM(name) struct rw_semaphore name = __RWSEM_INITIALIZER(name)
static inline void init_rwsem(struct rw_semaphore *sem)
{
    atomic_set(&sem->count, 0);
    atomic_set(&sem->waiting_writers, 0);
    init_waitqueue_head(&sem->wait);
}
static inline int rwsem_is_locked(struct rw_semaphore *sem) { return atomic_read(&sem->count) != 0; }
static inline int rwsem_is_contended(struct rw_semaphore *sem) { return waitqueue_active(&sem->wait); }
int down_read_trylock(struct rw_semaphore *sem);
void down_read(struct rw_semaphore *sem);
int down_read_interruptible(struct rw_semaphore *sem);
int down_read_killable(struct rw_semaphore *sem);
int down_write_trylock(struct rw_semaphore *sem);
void down_write(struct rw_semaphore *sem);
int down_write_killable(struct rw_semaphore *sem);
void up_read(struct rw_semaphore *sem);
void up_write(struct rw_semaphore *sem);
void downgrade_write(struct rw_semaphore *sem);
#endif
