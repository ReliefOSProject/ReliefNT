/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/processor.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/pm_runtime.h>
#include "power.h"

struct workqueue_struct *pm_wq;
EXPORT_SYMBOL_GPL(pm_wq);

static int __init pm_init_workqueue(void)
{
    pm_wq = alloc_workqueue("pm", WQ_FREEZABLE, 0);
    return pm_wq ? 0 : -ENOMEM;
}
core_initcall(pm_init_workqueue);

/* Charge time to the stable state at the beginning of a transition. */
static void update_accounting(struct dev_pm_info *p)
{
    u64 now = ktime_get_ns();
    if (!p->disable_depth && now > p->accounting_timestamp) {
        u64 elapsed = now - p->accounting_timestamp;
        if (p->runtime_status == RPM_SUSPENDED || p->runtime_status == RPM_RESUMING)
            p->suspended_time += elapsed;
        else
            p->active_time += elapsed;
    }
    p->accounting_timestamp = now;
}

static void rpm_set_status(struct dev_pm_info *p, enum rpm_status status)
{
    update_accounting(p);
    WRITE_ONCE(p->runtime_status, status);
}

static u64 rpm_accounted_time(struct device *dev, bool active)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->power.lock, flags);
    update_accounting(&dev->power);
    u64 time = active ? dev->power.active_time : dev->power.suspended_time;
    spin_unlock_irqrestore(&dev->power.lock, flags);
    return time;
}

u64 pm_runtime_active_time(struct device *dev) { return rpm_accounted_time(dev, true); }
u64 pm_runtime_suspended_time(struct device *dev) { return rpm_accounted_time(dev, false); }
EXPORT_SYMBOL_GPL(pm_runtime_suspended_time);

u64 pm_runtime_autosuspend_expiration(struct device *dev)
{
    int ms = READ_ONCE(dev->power.autosuspend_delay);
    if (!dev->power.use_autosuspend || ms < 0) return 0;
    u64 expires = READ_ONCE(dev->power.last_busy) + (u64)ms * NSEC_PER_MSEC;
    return expires > ktime_get_ns() ? expires : 0;
}
EXPORT_SYMBOL_GPL(pm_runtime_autosuspend_expiration);

static int rpm_callback(struct device *dev, enum rpm_request req)
{
    if (dev->power.no_callbacks) return 0;
    const struct dev_pm_ops *ops = dev->pm_domain ? &dev->pm_domain->ops :
        dev->type && dev->type->pm ? dev->type->pm :
        dev->class && dev->class->pm ? dev->class->pm : dev->bus ? dev->bus->pm : NULL;
    int (*fn)(struct device *) = NULL;
    for (int pass = 0; !fn && pass < 2; ++pass) {
        if (pass) ops = dev->driver ? dev->driver->pm : NULL;
        if (!ops) continue;
        if (req == RPM_REQ_IDLE) fn = ops->runtime_idle;
        else if (req == RPM_REQ_RESUME) fn = ops->runtime_resume;
        else fn = ops->runtime_suspend;
    }
    if (!fn) return 0;
    if (!dev->power.irq_safe) return fn(dev);
    unsigned long flags;
    local_irq_save(flags);
    int ret = fn(dev);
    local_irq_restore(flags);
    return ret;
}

static int rpm_check_suspend_allowed(struct dev_pm_info *p)
{
    if (p->runtime_error) return -EINVAL;
    if (p->disable_depth) return -EACCES;
    if (atomic_read(&p->usage_count)) return -EAGAIN;
    if (!p->ignore_children && atomic_read(&p->child_count)) return -EBUSY;
    if (p->deferred_resume || p->request == RPM_REQ_RESUME) return -EAGAIN;
    return p->runtime_status == RPM_SUSPENDED;
}

static int rpm_drop_usage(struct dev_pm_info *p, int flags)
{
    if (!(flags & RPM_GET_PUT)) return 0;
    int count = atomic_dec_return(&p->usage_count);
    if (count >= 0) return count;
    atomic_inc(&p->usage_count);
    return -EINVAL;
}

/* Called under power.lock. A resume supersedes every queued idle request. */
static void rpm_queue(struct dev_pm_info *p, enum rpm_request request)
{
    p->request = request;
    if (!p->request_pending) {
        p->request_pending = true;
        queue_work(pm_wq ? pm_wq : system_freezable_wq, &p->work);
    }
}

static void rpm_cancel(struct dev_pm_info *p)
{
    p->request = RPM_REQ_NONE;
    if (p->timer_expires) {
        p->timer_expires = 0;
        hrtimer_try_to_cancel(&p->suspend_timer);
    }
}

static void rpm_start_timer(struct dev_pm_info *p, u64 expires, bool autosuspend)
{
    p->request = RPM_REQ_NONE;
    p->timer_autosuspends = autosuspend;
    p->timer_expires = expires;
    hrtimer_start(&p->suspend_timer, expires, HRTIMER_MODE_ABS);
}

static enum hrtimer_restart pm_suspend_timer_fn(struct hrtimer *timer)
{
    struct dev_pm_info *p = container_of(timer, struct dev_pm_info, suspend_timer);
    unsigned long flags;
    spin_lock_irqsave(&p->lock, flags);
    if (p->timer_expires && p->timer_expires <= ktime_get_ns()) {
        p->timer_expires = 0;
        if (!rpm_check_suspend_allowed(p))
            rpm_queue(p, p->timer_autosuspends ? RPM_REQ_AUTOSUSPEND : RPM_REQ_SUSPEND);
    }
    spin_unlock_irqrestore(&p->lock, flags);
    return HRTIMER_NORESTART;
}

static void pm_runtime_work(struct work_struct *work)
{
    struct dev_pm_info *p = container_of(work, struct dev_pm_info, work);
    struct device *dev = container_of(p, struct device, power);
    unsigned long flags;
    spin_lock_irqsave(&p->lock, flags);
    enum rpm_request req = p->request;
    p->request_pending = false;
    p->request = RPM_REQ_NONE;
    spin_unlock_irqrestore(&p->lock, flags);
    switch (req) {
    case RPM_REQ_IDLE: __pm_runtime_idle(dev, RPM_NOWAIT); break;
    case RPM_REQ_RESUME: __pm_runtime_resume(dev, RPM_NOWAIT); break;
    case RPM_REQ_SUSPEND: __pm_runtime_suspend(dev, RPM_NOWAIT); break;
    case RPM_REQ_AUTOSUSPEND: __pm_runtime_suspend(dev, RPM_NOWAIT | RPM_AUTO); break;
    default: break;
    }
}

static bool rpm_changing(struct dev_pm_info *p)
{
    enum rpm_status status = READ_ONCE(p->runtime_status);
    return status == RPM_SUSPENDING || status == RPM_RESUMING;
}

static void rpm_wait(struct dev_pm_info *p)
{
    if (p->irq_safe) {
        while (rpm_changing(p)) cpu_relax();
    } else {
        wait_event(p->wait_queue, !rpm_changing(p));
    }
}

int __pm_runtime_idle(struct device *dev, int rpmflags)
{
    struct dev_pm_info *p = &dev->power;
    unsigned long flags;
    int ret = rpm_drop_usage(p, rpmflags);
    if (ret) return ret < 0 ? ret : 0;
    spin_lock_irqsave(&p->lock, flags);
    ret = rpm_check_suspend_allowed(p);
    if (ret) goto done;
    if (p->runtime_status != RPM_ACTIVE || p->request > RPM_REQ_IDLE) {
        ret = -EAGAIN;
        goto done;
    }
    if (p->idle_notification) {
        ret = -EINPROGRESS;
        goto done;
    }
    if (rpmflags & RPM_ASYNC) {
        rpm_queue(p, RPM_REQ_IDLE);
        goto done;
    }
    p->request = RPM_REQ_NONE;
    p->idle_notification = true;
    spin_unlock_irqrestore(&p->lock, flags);
    ret = rpm_callback(dev, RPM_REQ_IDLE);
    spin_lock_irqsave(&p->lock, flags);
    p->idle_notification = false;
    spin_unlock_irqrestore(&p->lock, flags);
    wake_up_all(&p->wait_queue);
    return ret ? ret : __pm_runtime_suspend(dev, (rpmflags & RPM_NOWAIT) | RPM_AUTO);
done:
    spin_unlock_irqrestore(&p->lock, flags);
    return ret;
}
EXPORT_SYMBOL_GPL(__pm_runtime_idle);

int __pm_runtime_suspend(struct device *dev, int rpmflags)
{
    struct dev_pm_info *p = &dev->power;
    struct device *parent = dev->parent;
    unsigned long flags;
    int ret = rpm_drop_usage(p, rpmflags);
    if (ret) return ret < 0 ? ret : 0;
retry:
    spin_lock_irqsave(&p->lock, flags);
    ret = rpm_check_suspend_allowed(p);
    if (ret) goto done;
    if (p->runtime_status == RPM_RESUMING && !(rpmflags & RPM_ASYNC)) {
        ret = -EAGAIN;
        goto done;
    }
    if (p->runtime_status == RPM_SUSPENDING) {
        if (rpmflags & (RPM_ASYNC | RPM_NOWAIT)) {
            ret = -EINPROGRESS;
            goto done;
        }
        spin_unlock_irqrestore(&p->lock, flags);
        rpm_wait(p);
        goto retry;
    }
    if (rpmflags & RPM_AUTO) {
        u64 expires = pm_runtime_autosuspend_expiration(dev);
        if (expires) {
            rpm_start_timer(p, expires, true);
            goto done;
        }
    }
    rpm_cancel(p);
    if (rpmflags & RPM_ASYNC) {
        rpm_queue(p, (rpmflags & RPM_AUTO) ? RPM_REQ_AUTOSUSPEND : RPM_REQ_SUSPEND);
        goto done;
    }
    rpm_set_status(p, RPM_SUSPENDING);
    spin_unlock_irqrestore(&p->lock, flags);
    ret = rpm_callback(dev, RPM_REQ_SUSPEND);
    if (!ret && !p->irq_safe) rpm_put_suppliers(dev);
    spin_lock_irqsave(&p->lock, flags);
    bool resume = p->deferred_resume;
    p->deferred_resume = false;
    if (ret) {
        rpm_set_status(p, RPM_ACTIVE);
        if (ret != -EAGAIN && ret != -EBUSY) p->runtime_error = ret;
        else if (rpmflags & RPM_AUTO) {
            u64 expires = pm_runtime_autosuspend_expiration(dev);
            if (expires) rpm_start_timer(p, expires, true);
        }
    } else {
        rpm_set_status(p, RPM_SUSPENDED);
        if (parent) atomic_dec(&parent->power.child_count);
    }
    spin_unlock_irqrestore(&p->lock, flags);
    wake_up_all(&p->wait_queue);
    if (!ret && resume) {
        pm_runtime_resume(dev);
        return -EAGAIN;
    }
    if (!ret && parent && !p->irq_safe && !parent->power.ignore_children) pm_request_idle(parent);
    return ret;
done:
    spin_unlock_irqrestore(&p->lock, flags);
    return ret;
}
EXPORT_SYMBOL_GPL(__pm_runtime_suspend);

int __pm_runtime_resume(struct device *dev, int rpmflags)
{
    struct dev_pm_info *p = &dev->power;
    struct device *parent = !p->irq_safe ? dev->parent : NULL;
    if (rpmflags & RPM_GET_PUT) pm_runtime_get_noresume(dev);
    int ret;
    unsigned long flags;
retry:
    spin_lock_irqsave(&p->lock, flags);
    if (p->runtime_error) { ret = -EINVAL; goto done; }
    if (p->disable_depth) { ret = -EACCES; goto done; }
    if (!p->timer_autosuspends) rpm_cancel(p);
    else p->request = RPM_REQ_NONE;
    if (p->runtime_status == RPM_ACTIVE) { ret = 1; goto done; }
    if (rpm_changing(p)) {
        if (rpmflags & (RPM_ASYNC | RPM_NOWAIT)) {
            if (p->runtime_status == RPM_SUSPENDING) {
                p->deferred_resume = true;
                ret = 0;
            } else ret = -EINPROGRESS;
            goto done;
        }
        spin_unlock_irqrestore(&p->lock, flags);
        rpm_wait(p);
        goto retry;
    }
    if (rpmflags & RPM_ASYNC) {
        rpm_queue(p, RPM_REQ_RESUME);
        ret = 0;
        goto done;
    }
    rpm_set_status(p, RPM_RESUMING);
    spin_unlock_irqrestore(&p->lock, flags);
    ret = 0;
    if (parent) {
        pm_runtime_get_noresume(parent);
        if (pm_runtime_enabled(parent) && !parent->power.ignore_children &&
            pm_runtime_resume(parent) < 0)
            ret = -EBUSY;
    }
    if (!ret && !p->irq_safe) ret = rpm_get_suppliers(dev);
    if (!ret) {
        ret = rpm_callback(dev, RPM_REQ_RESUME);
        if (ret && !p->irq_safe) rpm_put_suppliers(dev);
    }
    spin_lock_irqsave(&p->lock, flags);
    if (!ret) {
        rpm_set_status(p, RPM_ACTIVE);
        pm_runtime_mark_last_busy(dev);
        if (dev->parent) atomic_inc(&dev->parent->power.child_count);
    } else {
        rpm_set_status(p, RPM_SUSPENDED);
        if (ret != -EBUSY) p->runtime_error = ret;
    }
    spin_unlock_irqrestore(&p->lock, flags);
    wake_up_all(&p->wait_queue);
    if (parent) pm_runtime_put(parent);
    if (!ret) pm_request_idle(dev);
    return ret;
done:
    spin_unlock_irqrestore(&p->lock, flags);
    return ret;
}
EXPORT_SYMBOL_GPL(__pm_runtime_resume);

static int rpm_get_if_active(struct device *dev, bool in_use)
{
    struct dev_pm_info *p = &dev->power;
    unsigned long flags;
    spin_lock_irqsave(&p->lock, flags);
    int ret = 0;
    if (p->disable_depth) ret = -EINVAL;
    else if (p->runtime_status == RPM_ACTIVE) {
        int old = atomic_read(&p->usage_count);
        while (!in_use || old > 0) {
            int value = atomic_cmpxchg(&p->usage_count, old, old + 1);
            if (value == old) { ret = 1; break; }
            old = value;
        }
    }
    spin_unlock_irqrestore(&p->lock, flags);
    return ret;
}

int pm_runtime_get_if_active(struct device *dev) { return rpm_get_if_active(dev, false); }
EXPORT_SYMBOL_GPL(pm_runtime_get_if_active);
int pm_runtime_get_if_in_use(struct device *dev) { return rpm_get_if_active(dev, true); }
EXPORT_SYMBOL_GPL(pm_runtime_get_if_in_use);

int pm_schedule_suspend(struct device *dev, unsigned int delay)
{
    if (!delay) return __pm_runtime_suspend(dev, RPM_ASYNC);
    unsigned long flags;
    spin_lock_irqsave(&dev->power.lock, flags);
    int ret = rpm_check_suspend_allowed(&dev->power);
    if (!ret) rpm_start_timer(&dev->power, ktime_get_ns() + (u64)delay * NSEC_PER_MSEC, false);
    spin_unlock_irqrestore(&dev->power.lock, flags);
    return ret;
}
EXPORT_SYMBOL_GPL(pm_schedule_suspend);

int __pm_runtime_set_status(struct device *dev, unsigned int status)
{
    if (status != RPM_ACTIVE && status != RPM_SUSPENDED) return -EINVAL;
    struct dev_pm_info *p = &dev->power;
    struct device *parent = dev->parent;
    unsigned long flags;
    spin_lock_irqsave(&p->lock, flags);
    if (!p->disable_depth && !p->runtime_error) {
        spin_unlock_irqrestore(&p->lock, flags);
        return -EAGAIN;
    }
    p->disable_depth++;
    spin_unlock_irqrestore(&p->lock, flags);
    int ret = status == RPM_ACTIVE ? rpm_get_suppliers(dev) : 0;
    if (ret) status = RPM_SUSPENDED;
    bool notify = false;
    spin_lock_irqsave(&p->lock, flags);
    if (parent && p->runtime_status != (enum rpm_status)status) {
        spin_lock(&parent->power.lock);
        if (status == RPM_ACTIVE) {
            if (!parent->power.ignore_children && !pm_runtime_active(parent)) ret = -EBUSY;
            else atomic_inc(&parent->power.child_count);
        } else {
            if (atomic_read(&parent->power.child_count)) atomic_dec(&parent->power.child_count);
            notify = !parent->power.ignore_children;
        }
        spin_unlock(&parent->power.lock);
    }
    if (!ret || status == RPM_SUSPENDED) rpm_set_status(p, status);
    if (!ret) p->runtime_error = 0;
    p->disable_depth--;
    spin_unlock_irqrestore(&p->lock, flags);
    if (ret || status == RPM_SUSPENDED) rpm_put_suppliers(dev);
    if (notify) pm_request_idle(parent);
    return ret;
}
EXPORT_SYMBOL_GPL(__pm_runtime_set_status);

static void rpm_barrier(struct dev_pm_info *p)
{
    unsigned long flags;
    spin_lock_irqsave(&p->lock, flags);
    rpm_cancel(p);
    spin_unlock_irqrestore(&p->lock, flags);
    hrtimer_cancel(&p->suspend_timer);
    if (current_work() == &p->work) return;
    if (cancel_work_sync(&p->work)) {
        spin_lock_irqsave(&p->lock, flags);
        p->request_pending = false;
        if (p->request != RPM_REQ_NONE) rpm_queue(p, p->request);
        spin_unlock_irqrestore(&p->lock, flags);
    }
    wait_event(p->wait_queue, !rpm_changing(p) && !READ_ONCE(p->idle_notification));
}

int pm_runtime_barrier(struct device *dev)
{
    pm_runtime_get_noresume(dev);
    bool resume = READ_ONCE(dev->power.request) == RPM_REQ_RESUME;
    if (resume) pm_runtime_resume(dev);
    rpm_barrier(&dev->power);
    pm_runtime_put_noidle(dev);
    return resume;
}
EXPORT_SYMBOL_GPL(pm_runtime_barrier);

void pm_runtime_enable(struct device *dev)
{
    unsigned long flags;
    struct dev_pm_info *p = &dev->power;
    spin_lock_irqsave(&p->lock, flags);
    if (p->disable_depth && !--p->disable_depth) {
        p->last_status = RPM_INVALID;
        p->accounting_timestamp = ktime_get_ns();
    }
    spin_unlock_irqrestore(&p->lock, flags);
}
EXPORT_SYMBOL_GPL(pm_runtime_enable);

void __pm_runtime_disable(struct device *dev, bool check_resume)
{
    unsigned long flags;
    struct dev_pm_info *p = &dev->power;
    spin_lock_irqsave(&p->lock, flags);
    if (check_resume && !p->disable_depth && p->request == RPM_REQ_RESUME) {
        pm_runtime_get_noresume(dev);
        spin_unlock_irqrestore(&p->lock, flags);
        pm_runtime_resume(dev);
        spin_lock_irqsave(&p->lock, flags);
        pm_runtime_put_noidle(dev);
    }
    if (!p->disable_depth) update_accounting(p);
    bool first = p->disable_depth++ == 0;
    spin_unlock_irqrestore(&p->lock, flags);
    if (first) {
        rpm_barrier(p);
        p->last_status = p->runtime_status;
    }
}
EXPORT_SYMBOL_GPL(__pm_runtime_disable);

void pm_runtime_forbid(struct device *dev)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->power.lock, flags);
    bool forbid = dev->power.runtime_auto;
    dev->power.runtime_auto = false;
    if (forbid) pm_runtime_get_noresume(dev);
    spin_unlock_irqrestore(&dev->power.lock, flags);
    if (forbid) pm_runtime_resume(dev);
}
EXPORT_SYMBOL_GPL(pm_runtime_forbid);

void pm_runtime_allow(struct device *dev)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->power.lock, flags);
    bool allow = !dev->power.runtime_auto;
    dev->power.runtime_auto = true;
    spin_unlock_irqrestore(&dev->power.lock, flags);
    if (allow) pm_runtime_put_sync(dev);
}
EXPORT_SYMBOL_GPL(pm_runtime_allow);

void pm_runtime_no_callbacks(struct device *dev)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->power.lock, flags);
    dev->power.no_callbacks = true;
    spin_unlock_irqrestore(&dev->power.lock, flags);
    if (device_is_registered(dev)) dpm_sysfs_remove(dev);
}
EXPORT_SYMBOL_GPL(pm_runtime_no_callbacks);

void pm_runtime_irq_safe(struct device *dev)
{
    if (dev->power.irq_safe) return;
    if (dev->parent) pm_runtime_get_sync(dev->parent);
    dev->power.irq_safe = true;
}
EXPORT_SYMBOL_GPL(pm_runtime_irq_safe);

static void update_autosuspend(struct device *dev, bool set_delay, int value)
{
    struct dev_pm_info *p = &dev->power;
    unsigned long flags;
    spin_lock_irqsave(&p->lock, flags);
    bool old = p->use_autosuspend && p->autosuspend_delay < 0;
    if (set_delay) WRITE_ONCE(p->autosuspend_delay, value);
    else p->use_autosuspend = value != 0;
    bool blocked = p->use_autosuspend && p->autosuspend_delay < 0;
    if (blocked && !old) pm_runtime_get_noresume(dev);
    if (old && !blocked) pm_runtime_put_noidle(dev);
    spin_unlock_irqrestore(&p->lock, flags);
    if (blocked && !old) pm_runtime_resume(dev);
    if (!blocked) pm_runtime_idle(dev);
}

void __pm_runtime_use_autosuspend(struct device *dev, bool use)
{
    update_autosuspend(dev, false, use);
}
EXPORT_SYMBOL_GPL(__pm_runtime_use_autosuspend);

void pm_runtime_set_autosuspend_delay(struct device *dev, int delay)
{
    update_autosuspend(dev, true, delay);
}
EXPORT_SYMBOL_GPL(pm_runtime_set_autosuspend_delay);

static int child_memalloc_noio(struct device *dev, void *data)
{
    (void)data;
    return dev->power.memalloc_noio;
}

void pm_runtime_set_memalloc_noio(struct device *dev, bool enable)
{
    static DEFINE_MUTEX(noio_lock);
    mutex_lock(&noio_lock);
    for (; dev; dev = dev->parent) {
        if (dev->power.memalloc_noio == enable) break;
        if (!enable && device_for_each_child(dev, NULL, child_memalloc_noio)) break;
        dev->power.memalloc_noio = enable;
    }
    mutex_unlock(&noio_lock);
}
EXPORT_SYMBOL_GPL(pm_runtime_set_memalloc_noio);

static void devm_pm_runtime_disable(void *data)
{
    struct device *dev = data;
    pm_runtime_dont_use_autosuspend(dev);
    pm_runtime_disable(dev);
}

int devm_pm_runtime_enable(struct device *dev)
{
    pm_runtime_enable(dev);
    return devm_add_action_or_reset(dev, devm_pm_runtime_disable, dev);
}
EXPORT_SYMBOL_GPL(devm_pm_runtime_enable);

void pm_runtime_init(struct device *dev)
{
    struct dev_pm_info *p = &dev->power;
    spin_lock_init(&p->lock);
    p->power_state = PMSG_ON;
    p->runtime_status = RPM_SUSPENDED;
    p->last_status = RPM_INVALID;
    p->disable_depth = 1;
    p->runtime_auto = true;
    p->request = RPM_REQ_NONE;
    atomic_set(&p->usage_count, 0);
    atomic_set(&p->child_count, 0);
    INIT_WORK(&p->work, pm_runtime_work);
    init_waitqueue_head(&p->wait_queue);
    hrtimer_init(&p->suspend_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
    p->suspend_timer.function = pm_suspend_timer_fn;
}

void pm_runtime_reinit(struct device *dev)
{
    if (pm_runtime_enabled(dev)) return;
    if (dev->power.runtime_status == RPM_ACTIVE) pm_runtime_set_suspended(dev);
    if (dev->power.irq_safe) {
        dev->power.irq_safe = false;
        if (dev->parent) pm_runtime_put(dev->parent);
    }
}

void pm_runtime_remove(struct device *dev)
{
    __pm_runtime_disable(dev, false);
    pm_runtime_reinit(dev);
}

int pm_runtime_force_suspend(struct device *dev)
{
    struct dev_pm_info *p = &dev->power;
    pm_runtime_disable(dev);
    if (pm_runtime_status_suspended(dev)) return 0;
    int ret = rpm_callback(dev, RPM_REQ_SUSPEND);
    if (ret) pm_runtime_enable(dev);
    else if (atomic_read(&p->usage_count) <= 1 && (p->ignore_children || !atomic_read(&p->child_count)))
        pm_runtime_set_suspended(dev);
    else {
        rpm_set_status(p, RPM_SUSPENDED);
        p->needs_force_resume = true;
    }
    return ret;
}
EXPORT_SYMBOL_GPL(pm_runtime_force_suspend);

int pm_runtime_force_resume(struct device *dev)
{
    struct dev_pm_info *p = &dev->power;
    int ret = 0;
    if (p->needs_force_resume && pm_runtime_status_suspended(dev)) {
        rpm_set_status(p, RPM_ACTIVE);
        ret = rpm_callback(dev, RPM_REQ_RESUME);
        if (ret) pm_runtime_set_suspended(dev);
        else pm_runtime_mark_last_busy(dev);
    }
    p->needs_force_resume = false;
    pm_runtime_enable(dev);
    return ret;
}
EXPORT_SYMBOL_GPL(pm_runtime_force_resume);
