/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/cgroup.h>
#include <reliefnt/deferred.h>
#include <reliefnt/fuse.h>
#include <reliefnt/lock.h>
#include <reliefnt/workqueue.h>
#include <reliefnt/usb.h>
#include <reliefnt/mount.h>
#include <reliefnt/devfs.h>
#include <reliefnt/graphics_service.h>
#include <reliefnt/driver_manager_phase.h>
#include <reliefnt/net.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/input.h>
#include <reliefnt/export.h>
#include <reliefnt/kthread.h>
#include <reliefnt/console.h>
#include <reliefnt/kernel.h>
#include <reliefnt/sched.h>
#include <reliefnt/storage.h>
#include <reliefnt/time.h>

/** @brief Poll protocol timers/NIC work once per tick using existing budgets.
 * @param work Permanent protocol work. @param context Unused NULL.
 * Poll-only NICs and IPv6 discovery need this heartbeat without syscalls.
 */
static void network_work(struct kernel_work *work,void *context)
{
    (void)context;
    net_namespace_reap();
    net_tcp_maintenance();
    (void)kernel_queue_delayed_work(work, 1);
}
/** @brief Service coalesced USB hosts, retrying busy manager admission later.
 * @param work Permanent USB work. @param context Unused NULL.
 */
static void usb_work(struct kernel_work *work,void *context)
{
    (void)context;usb_process_work();
    if(usb_service_pending())(void)kernel_queue_delayed_work(work,1);
}
/** @brief Service device and cgroup updates and retry bounded mount cleanup.
 * @param work Permanent VFS work. @param context Unused NULL.
 */
static void vfs_work(struct kernel_work *work,void *context)
{
    (void)context;
    (void)devtmpfs_refresh();
    cgroup2_service(16);
    (void)vfs_reclaim_mounts(2);
    if(vfs_reclaim_pending() || devtmpfs_pending())(void)kernel_queue_delayed_work(work,1);
}
/** @brief Service graphics fences/retirement at the existing tick cadence.
 * @param work Permanent dispatch work. @param context Unused NULL.
 * Service acquisition retains actual optional code only across its callback;
 * a queued permanent dispatcher never keeps an absent provider alive.
 */
static void graphics_work(struct kernel_work *work,void *context)
{
    (void)context;(void)graphics_service_process_retirements(2);
    if(graphics_service_present())(void)kernel_queue_delayed_work(work,1);
}
/** @brief Drain audio work with the existing admission and task-work budget.
 * @param work Unused permanent work. @param context Unused NULL.
 */
static void audio_work(struct kernel_work *work,void *context)
{ (void)work;(void)context;driver_manager_process_audio_faults(); }
/** @brief Drain interrupt-notified NICs without running the protocol stack in IRQ.
 * @param work Permanent core dispatcher. @param context Unused NULL argument.
 * A full NIC slice coalesces a successor; all callbacks use netdev owner pins.
 */
static void network_rx_work(struct kernel_work *work,void *context)
{ (void)work;(void)context;net_poll_rx_budget(64); }
/** @brief Service dirty mapped pages and aged native metadata.
 * @param work Permanent storage work. @param context Unused NULL.
 */
static void storage_work(struct kernel_work *work,void *context)
{
    (void)context;
    bool wrote = storage_writeback_expired(time_ticks());
#ifdef CONFIG_FUSE_FS
    uint64_t irq;
    kernel_execution_lock_irqsave(&irq);
    wrote |= fuse_writeback_run();
    kernel_execution_unlock_irqrestore(irq);
#endif
    (void)kernel_queue_delayed_work(work, wrote ? 1 : RELIEFNT_TICK_HZ);
}
static struct kernel_work storage=KERNEL_WORK_INIT(storage_work,NULL);
static struct kernel_work network=KERNEL_WORK_INIT(network_work,NULL);
static struct kernel_work services[]={
    KERNEL_WORK_INIT(usb_work,NULL),KERNEL_WORK_INIT(vfs_work,NULL),
    KERNEL_WORK_INIT(graphics_work,NULL),KERNEL_WORK_INIT(audio_work,NULL),
    KERNEL_WORK_INIT(network_rx_work,NULL)};
/** @brief Coalesce a builtin dispatcher while preserving subsystem ownership.
 * @param service Valid permanent service index. IRQ/task safe, no callback.
 */
void kernel_deferred_request(enum kernel_deferred_service service)
{ if((unsigned)service<sizeof(services)/sizeof(services[0]))(void)kernel_queue_work(&services[service]); }
/** @brief Start periodic network and storage maintenance; duplicate starts coalesce. */
void kernel_deferred_start(void)
{
    int rc=kernel_workqueue_start_workers();
    if(rc){console_fatal("[kthread] worker pool creation failed rc=%d\n",rc);kernel_idle_loop();}
    (void)kernel_queue_work(&network);
    (void)kernel_queue_delayed_work(&storage,RELIEFNT_TICK_HZ);
}
/** @brief Dispatch one schedulable kernel turn with short input checks. */
void kernel_deferred_run(void)
{
    input_process_pending();
    cgroup2_kick();
    struct task *caller=sched_current_task();
    if(caller && caller->kind==TASK_KIND_USER)(void)kthread_dispatch_user(1);
    else (void)kthread_dispatch(1);
    input_process_pending();
}
EXPORT_SYMBOL(kernel_deferred_request);
