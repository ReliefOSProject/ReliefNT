/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PM_H
#define _LINUX_PM_H
#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/hrtimer.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
struct device;
extern void (*pm_power_off)(void);
typedef struct pm_message { int event; } pm_message_t;
#define PM_EVENT_INVALID (-1)
#define PM_EVENT_ON       0x0000
#define PM_EVENT_FREEZE   0x0001
#define PM_EVENT_SUSPEND  0x0002
#define PM_EVENT_HIBERNATE 0x0004
#define PM_EVENT_QUIESCE  0x0008
#define PM_EVENT_RESUME   0x0010
#define PM_EVENT_THAW     0x0020
#define PM_EVENT_RESTORE  0x0040
#define PM_EVENT_RECOVER  0x0080
#define PM_EVENT_USER     0x0100
#define PM_EVENT_REMOTE   0x0200
#define PM_EVENT_AUTO     0x0400
#define PM_EVENT_SLEEP    (PM_EVENT_SUSPEND | PM_EVENT_HIBERNATE)
#define PMSG_ON           ((pm_message_t){ .event = PM_EVENT_ON })
#define PMSG_SUSPEND      ((pm_message_t){ .event = PM_EVENT_SUSPEND })
#define PMSG_RESUME       ((pm_message_t){ .event = PM_EVENT_RESUME })
#define PMSG_FREEZE       ((pm_message_t){ .event = PM_EVENT_FREEZE })
#define PMSG_IS_AUTO(msg) ((msg).event & PM_EVENT_AUTO)

#define PMSG_HIBERNATE ((pm_message_t){ .event = PM_EVENT_HIBERNATE })
#define PMSG_THAW ((pm_message_t){ .event = PM_EVENT_THAW })
#define PMSG_RESTORE ((pm_message_t){ .event = PM_EVENT_RESTORE })
#define PMSG_RECOVER ((pm_message_t){ .event = PM_EVENT_RECOVER })
#define PMSG_QUIESCE ((pm_message_t){ .event = PM_EVENT_QUIESCE })

struct dev_pm_ops {
    int (*prepare)(struct device *);
    void (*complete)(struct device *);
    int (*suspend)(struct device *);
    int (*resume)(struct device *);
    int (*freeze)(struct device *);
    int (*thaw)(struct device *);
    int (*poweroff)(struct device *);
    int (*restore)(struct device *);
    int (*suspend_late)(struct device *);
    int (*resume_early)(struct device *);
    int (*freeze_late)(struct device *);
    int (*thaw_early)(struct device *);
    int (*poweroff_late)(struct device *);
    int (*restore_early)(struct device *);
    int (*suspend_noirq)(struct device *);
    int (*resume_noirq)(struct device *);
    int (*freeze_noirq)(struct device *);
    int (*thaw_noirq)(struct device *);
    int (*poweroff_noirq)(struct device *);
    int (*restore_noirq)(struct device *);
    int (*runtime_suspend)(struct device *);
    int (*runtime_resume)(struct device *);
    int (*runtime_idle)(struct device *);
};

#define pm_ptr(p) (p)
#ifdef CONFIG_PM_SLEEP
#define pm_sleep_ptr(p) (p)
#else
#define pm_sleep_ptr(p) (0 ? (p) : NULL)
#endif
#define SYSTEM_SLEEP_PM_OPS(down, up) \
    .suspend = pm_sleep_ptr(down), .resume = pm_sleep_ptr(up), \
    .freeze = pm_sleep_ptr(down), .thaw = pm_sleep_ptr(up), \
    .poweroff = pm_sleep_ptr(down), .restore = pm_sleep_ptr(up),
#define LATE_SYSTEM_SLEEP_PM_OPS(down, up) \
    .suspend_late = pm_sleep_ptr(down), .resume_early = pm_sleep_ptr(up), \
    .freeze_late = pm_sleep_ptr(down), .thaw_early = pm_sleep_ptr(up), \
    .poweroff_late = pm_sleep_ptr(down), .restore_early = pm_sleep_ptr(up),
#define NOIRQ_SYSTEM_SLEEP_PM_OPS(down, up) \
    .suspend_noirq = pm_sleep_ptr(down), .resume_noirq = pm_sleep_ptr(up), \
    .freeze_noirq = pm_sleep_ptr(down), .thaw_noirq = pm_sleep_ptr(up), \
    .poweroff_noirq = pm_sleep_ptr(down), .restore_noirq = pm_sleep_ptr(up),
#define RUNTIME_PM_OPS(down, up, idle) \
    .runtime_suspend = (down), .runtime_resume = (up), .runtime_idle = (idle),
#define SET_RUNTIME_PM_OPS(down, up, idle) RUNTIME_PM_OPS(down, up, idle)
#define SET_SYSTEM_SLEEP_PM_OPS(down, up) SYSTEM_SLEEP_PM_OPS(down, up)
#define SET_LATE_SYSTEM_SLEEP_PM_OPS(down, up) LATE_SYSTEM_SLEEP_PM_OPS(down, up)
#define SET_NOIRQ_SYSTEM_SLEEP_PM_OPS(down, up) NOIRQ_SYSTEM_SLEEP_PM_OPS(down, up)
#define DEFINE_SIMPLE_DEV_PM_OPS(name, down, up) \
    const struct dev_pm_ops name = { SYSTEM_SLEEP_PM_OPS(down, up) }
#define SIMPLE_DEV_PM_OPS(name, down, up) DEFINE_SIMPLE_DEV_PM_OPS(name, down, up)
#define UNIVERSAL_DEV_PM_OPS(name, down, up, idle) \
    const struct dev_pm_ops name = { SYSTEM_SLEEP_PM_OPS(down, up) RUNTIME_PM_OPS(down, up, idle) }
#define EXPORT_DEV_PM_OPS(name) EXPORT_SYMBOL(name)
#define EXPORT_GPL_DEV_PM_OPS(name) EXPORT_SYMBOL_GPL(name)
#define EXPORT_DEV_SLEEP_PM_OPS(name) EXPORT_SYMBOL(name)
#define EXPORT_GPL_DEV_SLEEP_PM_OPS(name) EXPORT_SYMBOL_GPL(name)

enum rpm_status { RPM_INVALID = -1, RPM_ACTIVE, RPM_RESUMING, RPM_SUSPENDED, RPM_SUSPENDING };
enum rpm_request { RPM_REQ_NONE, RPM_REQ_IDLE, RPM_REQ_SUSPEND, RPM_REQ_AUTOSUSPEND, RPM_REQ_RESUME };

#define DPM_FLAG_NO_DIRECT_COMPLETE BIT(0)
#define DPM_FLAG_SMART_PREPARE BIT(1)
#define DPM_FLAG_SMART_SUSPEND BIT(2)
#define DPM_FLAG_MAY_SKIP_RESUME BIT(3)

struct dev_pm_info {
    pm_message_t power_state;
    bool can_wakeup, async_suspend, in_dpm_list, is_prepared, is_suspended;
    bool is_noirq_suspended, is_late_suspended, no_pm, early_init, direct_complete;
    u32 driver_flags;
    spinlock_t lock;
    bool should_wakeup;
    struct hrtimer suspend_timer;
    u64 timer_expires;
    struct work_struct work;
    wait_queue_head_t wait_queue;
    struct wake_irq *wakeirq;
    atomic_t usage_count, child_count;
    unsigned int disable_depth;
    bool idle_notification, request_pending, deferred_resume, needs_force_resume;
    bool runtime_auto, ignore_children, no_callbacks, irq_safe, use_autosuspend;
    bool timer_autosuspends, memalloc_noio;
    unsigned int links_count;
    enum rpm_request request;
    enum rpm_status runtime_status, last_status;
    int runtime_error, autosuspend_delay;
    u64 last_busy, active_time, suspended_time, accounting_timestamp;
    struct pm_subsys_data *subsys_data;
    void (*set_latency_tolerance)(struct device *, s32);
    struct dev_pm_qos *qos;
};

struct dev_pm_domain {
    struct dev_pm_ops ops;
    int (*start)(struct device *);
    void (*detach)(struct device *, bool power_off);
    int (*activate)(struct device *);
    void (*sync)(struct device *);
    void (*dismiss)(struct device *);
    int (*set_performance_state)(struct device *, unsigned int);
};

int pm_generic_prepare(struct device *dev);
void pm_generic_complete(struct device *dev);
int pm_generic_suspend(struct device *dev);
int pm_generic_resume(struct device *dev);
int pm_generic_freeze(struct device *dev);
int pm_generic_thaw(struct device *dev);
int pm_generic_poweroff(struct device *dev);
int pm_generic_restore(struct device *dev);
int pm_generic_suspend_late(struct device *dev);
int pm_generic_resume_early(struct device *dev);
int pm_generic_freeze_late(struct device *dev);
int pm_generic_thaw_early(struct device *dev);
int pm_generic_poweroff_late(struct device *dev);
int pm_generic_restore_early(struct device *dev);
int pm_generic_suspend_noirq(struct device *dev);
int pm_generic_resume_noirq(struct device *dev);
int pm_generic_freeze_noirq(struct device *dev);
int pm_generic_thaw_noirq(struct device *dev);
int pm_generic_poweroff_noirq(struct device *dev);
int pm_generic_restore_noirq(struct device *dev);
int pm_generic_runtime_suspend(struct device *dev);
int pm_generic_runtime_resume(struct device *dev);
int pm_generic_runtime_idle(struct device *dev);
int dev_pm_domain_attach(struct device *dev, bool power_on);
void dev_pm_domain_detach(struct device *dev, bool power_off);
void dev_pm_domain_set(struct device *dev, struct dev_pm_domain *pd);
#endif
