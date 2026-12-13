/* SPDX-License-Identifier: Apache-2.0 */
/** @file
 * @brief Task8 host fixture: epoll user.
 * Controlled substitutes model only the boundaries asserted by this fixture.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../kernel/syscall/event/epoll.c"
#include "modules/kmsg.h"
#include <reliefnt/swap.h>
static struct task current;
static struct epoll_event output[2];
static uint64_t swapped, invalid;
static bool contended;
static unsigned preparations;
struct fixture_mount_view { uint64_t generation, seen; };
int swap_prepare_user_range(struct task *task,uint64_t address,uint64_t length,bool writing)
{
    assert(task==&current && length==sizeof(struct epoll_event) && writing);++preparations;
    if(address==swapped){if(contended)return SWAP_STORAGE_CONTENDED;swapped=0;}
    return 0;
}
bool user_range_writable(uint64_t address,uint64_t length)
{
    uint64_t start=(uintptr_t)output;
    return address>=start && address-start<=sizeof(output) && length<=sizeof(output)-(address-start) &&
           address!=swapped && address!=invalid;
}
uint64_t kernel_poll_readiness_generation(void) { return 0; }
uint64_t task_socket_event_generation(const struct task_file *file) { (void)file;return 0; }
uint64_t task_socket_write_generation(const struct task_file *file)
{ (void)file; return 0; }
uint64_t input_evdev_event_generation_vt(uint32_t kind,uint64_t token,uint32_t vt)
{ (void)kind;(void)token;(void)vt;return 0; }
uint64_t time_ticks(void) { return 100; }
bool vfs_file_poll(struct vfs_open_file *file,short events,bool consume,uint64_t *generation,short *ready)
{
    if(!file)return false;
    struct fixture_mount_view *view=(struct fixture_mount_view *)file;
    if(generation)*generation=view->generation;
    *ready=events&POLLIN;
    if(view->seen!=view->generation) {
        *ready|=POLLERR|(events&POLLPRI);
        if(consume)view->seen=view->generation;
    }
    return true;
}
int64_t syscall_poll_probe(struct task *task,struct pollfd *p,uint32_t count,int64_t timeout,uint64_t generation)
{
    assert(task==&current && count==1 && !timeout);(void)generation;
    if(!task->syscall_file || !vfs_file_poll(task->syscall_file->provider_file,p->events,false,NULL,&p->revents))
        p->revents=POLLIN;
    return 1;
}
/** @brief Model the single-threaded epoll source lock and detect recursion. */
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{
    assert(lock == &epoll_source_lock && !lock->state);
    *flags = 0;
    lock->state = 1;
}

/** @brief Verify that the fixture releases exactly the source lock it holds. */
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{
    assert(lock == &epoll_source_lock && lock->state && !flags);
    lock->state = 0;
}

/** @brief A zero-timeout copyout must never sleep on the exclusive wait queue. */
int kernel_wait_queue_sleep_current_until(struct kernel_wait_queue *queue, uint64_t tick)
{
    (void)queue;
    (void)tick;
    assert(0);
    return -1;
}

/** @brief A nonblocking epoll probe must not park on the shared queue. */
int64_t syscall_poll_park(struct task *task,int64_t timeout,uint64_t generation,uint32_t wait,bool periodic)
{ (void)task;(void)timeout;(void)generation;(void)wait;(void)periodic;assert(0);return 0; }
int main(void)
{
    current.kind=TASK_KIND_USER;
    struct task_epoll_entry items[2]={
        {.fd=4,.events=EPOLLIN|EPOLLET|EPOLLONESHOT,.data=41,.active=1},
        {.fd=5,.events=EPOLLIN|EPOLLET|EPOLLONESHOT,.data=42,.active=1}};
    struct task_epoll epoll={.entries=2,.capacity=2,.item=items};
    /* Only two records are mapped, although the valid address range is large. */
    swapped=(uintptr_t)&output[0];contended=true;
    assert(syscall_epoll_wait_common(&current,&epoll,(uintptr_t)output,1000000,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(!items[0].ready && !items[0].disabled && !items[1].ready && !output[0].events);
    swapped=(uintptr_t)&output[1];
    assert(syscall_epoll_wait_common(&current,&epoll,(uintptr_t)output,1000000,0)==1);
    assert(output[0].data==41 && items[0].disabled && !items[1].ready && !items[1].disabled);
    assert(syscall_epoll_wait_common(&current,&epoll,(uintptr_t)&output[1],1000000,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(!items[1].ready && !items[1].disabled);
    contended=false;
    assert(syscall_epoll_wait_common(&current,&epoll,(uintptr_t)&output[1],1000000,0)==1);
    assert(output[1].data==42 && items[1].disabled && preparations);
    items[0].ready=items[0].disabled=items[1].ready=items[1].disabled=0;
    invalid=(uintptr_t)&output[1];memset(output,0,sizeof(output));
    assert(syscall_epoll_wait_common(&current,&epoll,(uintptr_t)output,1000000,0)==1);
    assert(items[0].disabled && !items[1].disabled && !items[1].ready && output[0].data==41);
    struct fixture_mount_view view={.generation=2,.seen=1};
    struct task_file source={.provider_file=(struct vfs_open_file *)&view};
    struct task_epoll_watch watch={.file=&source};
    struct task_epoll_entry mount_entry={.fd=6,.events=EPOLLIN|EPOLLET,.active=1,.watch=&watch};
    struct task_epoll mount_epoll={.entries=1,.capacity=1,.item=&mount_entry};
    invalid=0;swapped=(uintptr_t)&output[0];contended=true;
    assert(syscall_epoll_wait_common(&current,&mount_epoll,(uintptr_t)output,1,0)==KERNEL_SYSCALL_SWAP_CONTENDED);
    assert(view.seen==1 && !mount_entry.ready);
    contended=false;
    assert(syscall_epoll_wait_common(&current,&mount_epoll,(uintptr_t)output,1,0)==1);
    assert(view.seen==2 && output[0].events==(EPOLLIN|EPOLLERR));
    assert(!syscall_epoll_wait_common(&current,&mount_epoll,(uintptr_t)output,1,0));
    puts("PASS epoll: bounded output, first contention, edge/oneshot and partial copy");
}
