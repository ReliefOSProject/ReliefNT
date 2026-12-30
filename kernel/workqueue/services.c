/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/cgroup.h>
#include <reliefnt/deferred.h>
#include <reliefnt/fuse.h>
#include <reliefnt/lock.h>
#include <linux/workqueue.h>
#include <reliefnt/mount.h>
#include <reliefnt/devfs.h>
#include <reliefnt/net.h>
#include <net/net_namespace.h>
#include <reliefnt/export.h>
#include <reliefnt/kthread.h>
#include <reliefnt/console.h>
#include <reliefnt/kernel.h>
#include <reliefnt/sched.h>
#include <reliefnt/storage.h>
#include <reliefnt/time.h>

/** @brief Poll protocol timers/NIC work once per tick using existing budgets.
 * @param work Permanent protocol work.
 * Poll-only NICs and IPv6 discovery need this heartbeat without syscalls.
 */
static void network_work(struct work_struct *work)
{
    net_namespace_reap();
    net_tcp_maintenance();
    (void)schedule_delayed_work(to_delayed_work(work), 1);
}
/** @brief Service device and cgroup updates and retry bounded mount cleanup.
 * @param work Permanent VFS work.
 */
static void vfs_work(struct work_struct *work)
{
    (void)devtmpfs_refresh();
    cgroup2_service(16);
    (void)vfs_reclaim_mounts(2);
    if(vfs_reclaim_pending() || devtmpfs_pending())(void)schedule_delayed_work(to_delayed_work(work),1);
}
/** @brief Drain interrupt-notified NICs without running the protocol stack in IRQ.
 * @param work Permanent core dispatcher.
 * A full NIC slice coalesces a successor; all callbacks use netdev owner pins.
 */
static void network_rx_work(struct work_struct *work)
{ (void)work;net_poll_rx_budget(64); }
/** @brief Service dirty mapped pages and aged native metadata.
 * @param work Permanent storage work.
 */
static void storage_work(struct work_struct *work)
{
    bool wrote = storage_writeback_expired(time_ticks());
#ifdef CONFIG_FUSE_FS
    uint64_t irq;
    kernel_execution_lock_irqsave(&irq);
    wrote |= fuse_writeback_run();
    kernel_execution_unlock_irqrestore(irq);
#endif
    (void)schedule_delayed_work(to_delayed_work(work), wrote ? 1 : RELIEFNT_TICK_HZ);
}
static DECLARE_DELAYED_WORK(storage, storage_work);
static DECLARE_DELAYED_WORK(network, network_work);
static DECLARE_DELAYED_WORK(vfs, vfs_work);
static DECLARE_WORK(network_rx, network_rx_work);

/** @brief Queue the requested service, allowing one pending callback per service. */
void kernel_deferred_request(enum kernel_deferred_service service)
{
    if (service == DEFERRED_VFS) schedule_delayed_work(&vfs, 0);
    else if (service == DEFERRED_NET_RX) schedule_work(&network_rx);
}

/** @brief Start the primary pools and periodic service jobs. */
void kernel_deferred_start(void)
{
    workqueue_init();
    schedule_delayed_work(&network, 0);
    schedule_delayed_work(&storage, HZ);
}
/** @brief Dispatch one schedulable kernel turn with short input checks. */
void kernel_deferred_run(void)
{
    cgroup2_kick();
    struct task_struct *caller=sched_current_task();
    if(caller && caller->kind==TASK_KIND_USER)(void)kthread_dispatch_user(1);
    else (void)kthread_dispatch(1);
}
EXPORT_SYMBOL(kernel_deferred_request);
