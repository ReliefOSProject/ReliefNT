/* SPDX-License-Identifier: Apache-2.0 */
#define pr_fmt(fmt) "reboot: " fmt
#include <linux/capability.h>
#include <linux/console.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/pm.h>
#include <linux/reboot.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/suspend.h>
#include <linux/syscalls.h>
#include <linux/syscore_ops.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <linux/pid_namespace.h>

enum reboot_type reboot_type = BOOT_ACPI;
enum reboot_mode reboot_mode;
EXPORT_SYMBOL_GPL(reboot_mode);
enum reboot_mode panic_reboot_mode = REBOOT_UNDEFINED;
int reboot_cpu, reboot_force, reboot_default = 1;
void (*pm_power_off)(void);
EXPORT_SYMBOL(pm_power_off);
DEFINE_MUTEX(system_transition_mutex);
static int C_A_D = 1;

static BLOCKING_NOTIFIER_HEAD(reboot_notifier_list);
static BLOCKING_NOTIFIER_HEAD(restart_prep_handler_list);
static BLOCKING_NOTIFIER_HEAD(power_off_prep_handler_list);
static ATOMIC_NOTIFIER_HEAD(restart_handler_list);
static ATOMIC_NOTIFIER_HEAD(power_off_handler_list);

int register_reboot_notifier(struct notifier_block *nb)
{
    return blocking_notifier_chain_register(&reboot_notifier_list, nb);
}
EXPORT_SYMBOL(register_reboot_notifier);

int unregister_reboot_notifier(struct notifier_block *nb)
{
    return blocking_notifier_chain_unregister(&reboot_notifier_list, nb);
}
EXPORT_SYMBOL(unregister_reboot_notifier);

static void release_reboot_notifier(void *data)
{
    unregister_reboot_notifier(data);
}

int devm_register_reboot_notifier(struct device *dev, struct notifier_block *nb)
{
    int ret = register_reboot_notifier(nb);
    return ret ? ret : devm_add_action_or_reset(dev, release_reboot_notifier, nb);
}
EXPORT_SYMBOL(devm_register_reboot_notifier);

int register_restart_handler(struct notifier_block *nb)
{
    return atomic_notifier_chain_register(&restart_handler_list, nb);
}
EXPORT_SYMBOL(register_restart_handler);

int unregister_restart_handler(struct notifier_block *nb)
{
    return atomic_notifier_chain_unregister(&restart_handler_list, nb);
}
EXPORT_SYMBOL(unregister_restart_handler);

struct sys_off_handler {
    struct notifier_block nb;
    int (*callback)(struct sys_off_data *);
    void *cb_data;
    struct device *dev;
    struct blocking_notifier_head *blocking;
    struct atomic_notifier_head *atomic;
};
static struct sys_off_handler platform_sys_off_handler;
static void (*platform_power_off)(void);

static int sys_off_notify(struct notifier_block *nb, unsigned long mode, void *cmd)
{
    struct sys_off_handler *h = container_of(nb, struct sys_off_handler, nb);
    struct sys_off_data data = {
        .mode = (int)mode, .cmd = cmd, .cb_data = h->cb_data, .dev = h->dev,
    };
    return h->callback(&data);
}

static void free_sys_off_handler(struct sys_off_handler *h)
{
    if (h == &platform_sys_off_handler)
        *h = (struct sys_off_handler){0};
    else
        kfree(h);
}

static struct sys_off_handler *add_sys_off_handler(struct device *dev, enum sys_off_mode mode,
        int priority, int (*callback)(struct sys_off_data *), void *cb_data)
{
    struct sys_off_handler *h;
    if (!callback) return ERR_PTR(-EINVAL);
    if (priority == SYS_OFF_PRIO_PLATFORM) {
        h = &platform_sys_off_handler;
        if (h->callback) return ERR_PTR(-EBUSY);
    } else {
        h = kzalloc(sizeof(*h), system_state > SYSTEM_RUNNING ? GFP_ATOMIC : GFP_KERNEL);
        if (!h) return ERR_PTR(-ENOMEM);
    }
    h->dev = dev;
    h->callback = callback;
    h->cb_data = cb_data;
    h->nb.notifier_call = sys_off_notify;
    h->nb.priority = priority;
    switch (mode) {
    case SYS_OFF_MODE_POWER_OFF_PREPARE:
        h->blocking = &power_off_prep_handler_list;
        break;
    case SYS_OFF_MODE_RESTART_PREPARE:
        h->blocking = &restart_prep_handler_list;
        break;
    case SYS_OFF_MODE_POWER_OFF:
        h->atomic = &power_off_handler_list;
        break;
    case SYS_OFF_MODE_RESTART:
        h->atomic = &restart_handler_list;
        break;
    default:
        free_sys_off_handler(h);
        return ERR_PTR(-EINVAL);
    }
    bool unique = priority != SYS_OFF_PRIO_DEFAULT;
    int ret;
    if (h->blocking)
        ret = unique ? blocking_notifier_chain_register_unique_prio(h->blocking, &h->nb) :
                       blocking_notifier_chain_register(h->blocking, &h->nb);
    else
        ret = unique ? atomic_notifier_chain_register_unique_prio(h->atomic, &h->nb) :
                       atomic_notifier_chain_register(h->atomic, &h->nb);
    if (!ret) return h;
    free_sys_off_handler(h);
    return ERR_PTR(ret);
}

struct sys_off_handler *register_sys_off_handler(enum sys_off_mode mode, int priority,
        int (*callback)(struct sys_off_data *), void *cb_data)
{
    return add_sys_off_handler(NULL, mode, priority, callback, cb_data);
}
EXPORT_SYMBOL_GPL(register_sys_off_handler);

void unregister_sys_off_handler(struct sys_off_handler *h)
{
    if (IS_ERR_OR_NULL(h)) return;
    int rc = h->blocking ? blocking_notifier_chain_unregister(h->blocking, &h->nb) :
                           atomic_notifier_chain_unregister(h->atomic, &h->nb);
    if (!rc) free_sys_off_handler(h);
}
EXPORT_SYMBOL_GPL(unregister_sys_off_handler);

static void release_sys_off(void *handler)
{
    unregister_sys_off_handler(handler);
}

int devm_register_sys_off_handler(struct device *dev, enum sys_off_mode mode, int priority,
                                 int (*callback)(struct sys_off_data *), void *cb_data)
{
    struct sys_off_handler *h = add_sys_off_handler(dev, mode, priority, callback, cb_data);
    return IS_ERR(h) ? PTR_ERR(h) : devm_add_action_or_reset(dev, release_sys_off, h);
}
EXPORT_SYMBOL_GPL(devm_register_sys_off_handler);

int devm_register_power_off_handler(struct device *dev, int (*callback)(struct sys_off_data *),
                                   void *cb_data)
{
    return devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF, SYS_OFF_PRIO_DEFAULT,
                                         callback, cb_data);
}
EXPORT_SYMBOL_GPL(devm_register_power_off_handler);

int devm_register_restart_handler(struct device *dev, int (*callback)(struct sys_off_data *),
                                 void *cb_data)
{
    return devm_register_sys_off_handler(dev, SYS_OFF_MODE_RESTART, SYS_OFF_PRIO_DEFAULT,
                                         callback, cb_data);
}
EXPORT_SYMBOL_GPL(devm_register_restart_handler);

static int invoke_platform_power_off(struct sys_off_data *data)
{
    (void)data;
    if (platform_power_off) platform_power_off();
    return NOTIFY_DONE;
}

int register_platform_power_off(void (*power_off)(void))
{
    if (!power_off) return -EINVAL;
    struct sys_off_handler *h = register_sys_off_handler(SYS_OFF_MODE_POWER_OFF,
        SYS_OFF_PRIO_PLATFORM, invoke_platform_power_off, NULL);
    if (IS_ERR(h)) return PTR_ERR(h);
    platform_power_off = power_off;
    return 0;
}

void unregister_platform_power_off(void (*power_off)(void))
{
    if (power_off && platform_power_off == power_off) {
        unregister_sys_off_handler(&platform_sys_off_handler);
        platform_power_off = NULL;
    }
}

static int legacy_pm_power_off(struct sys_off_data *data)
{
    (void)data;
    if (pm_power_off) pm_power_off();
    return NOTIFY_DONE;
}

bool kernel_can_power_off(void)
{
    return READ_ONCE(power_off_handler_list.head) || pm_power_off;
}

void do_kernel_power_off(void)
{
    struct sys_off_handler *legacy = NULL;
    if (pm_power_off)
        legacy = register_sys_off_handler(SYS_OFF_MODE_POWER_OFF, SYS_OFF_PRIO_DEFAULT,
                                          legacy_pm_power_off, NULL);
    atomic_notifier_call_chain(&power_off_handler_list, 0, NULL);
    unregister_sys_off_handler(legacy);
}

void do_kernel_restart(char *cmd)
{
    atomic_notifier_call_chain(&restart_handler_list, reboot_mode, cmd);
}

void migrate_to_reboot_cpu(void)
{
    unsigned int cpu = reboot_cpu;
    if (cpu >= nr_cpu_ids || !cpu_online(cpu)) {
        for_each_possible_cpu(cpu)
            if (cpu_online(cpu)) break;
    }
    if (cpu < nr_cpu_ids)
        sched_set_task_affinity(0, 1ULL << cpu);
}

void kernel_restart_prepare(char *cmd)
{
    blocking_notifier_call_chain(&reboot_notifier_list, SYS_RESTART, cmd);
    system_state = SYSTEM_RESTART;
    device_shutdown();
}

void kernel_restart(char *cmd)
{
    kernel_restart_prepare(cmd);
    blocking_notifier_call_chain(&restart_prep_handler_list, 0, NULL);
    migrate_to_reboot_cpu();
    syscore_shutdown();
    if (cmd) pr_emerg("Restarting system with command '%s'\n", cmd);
    else pr_emerg("Restarting system\n");
    pr_flush(1000, false);
    machine_restart(cmd);
}
EXPORT_SYMBOL_GPL(kernel_restart);

static void kernel_shutdown_prepare(enum system_states state)
{
    unsigned int event = state == SYSTEM_HALT ? SYS_HALT : SYS_POWER_OFF;
    blocking_notifier_call_chain(&reboot_notifier_list, event, NULL);
    system_state = state;
    device_shutdown();
}

void kernel_halt(void)
{
    kernel_shutdown_prepare(SYSTEM_HALT);
    migrate_to_reboot_cpu();
    syscore_shutdown();
    pr_emerg("System halted\n");
    pr_flush(1000, false);
    machine_halt();
}
EXPORT_SYMBOL_GPL(kernel_halt);

void kernel_power_off(void)
{
    kernel_shutdown_prepare(SYSTEM_POWER_OFF);
    blocking_notifier_call_chain(&power_off_prep_handler_list, 0, NULL);
    migrate_to_reboot_cpu();
    syscore_shutdown();
    pr_emerg("Power down\n");
    pr_flush(1000, false);
    machine_power_off();
}
EXPORT_SYMBOL_GPL(kernel_power_off);

void emergency_restart(void)
{
    machine_emergency_restart();
}
EXPORT_SYMBOL_GPL(emergency_restart);

static void deferred_cad(struct work_struct *work)
{
    (void)work;
    kernel_restart(NULL);
}

void ctrl_alt_del(void)
{
    static DECLARE_WORK(cad_work, deferred_cad);
    if (READ_ONCE(C_A_D)) schedule_work(&cad_work);
    else sched_signal_user_process(1, SIGINT);
}

long sys_reboot(int magic1, int magic2, unsigned int cmd, void __user *arg)
{
    struct task_struct *task = sched_current_task();
    struct pid_namespace *ns = task_active_pid_ns(task);
    if (!task_ns_capable(task, ns && ns != &init_pid_ns ? ns->user_ns : NULL, CAP_SYS_BOOT))
        return -EPERM;
    if ((unsigned int)magic1 != LINUX_REBOOT_MAGIC1 ||
        (magic2 != LINUX_REBOOT_MAGIC2 && magic2 != LINUX_REBOOT_MAGIC2A &&
         magic2 != LINUX_REBOOT_MAGIC2B && magic2 != LINUX_REBOOT_MAGIC2C))
        return -EINVAL;
    if (ns && ns != &init_pid_ns) return reboot_pid_ns(ns, cmd);
    if (cmd == LINUX_REBOOT_CMD_POWER_OFF && !kernel_can_power_off())
        cmd = LINUX_REBOOT_CMD_HALT;

    long ret = 0;
    char buffer[256];
    mutex_lock(&system_transition_mutex);
    switch (cmd) {
    case LINUX_REBOOT_CMD_RESTART:
        kernel_restart(NULL);
        break;
    case LINUX_REBOOT_CMD_CAD_ON:
    case LINUX_REBOOT_CMD_CAD_OFF:
        WRITE_ONCE(C_A_D, cmd == LINUX_REBOOT_CMD_CAD_ON);
        break;
    case LINUX_REBOOT_CMD_HALT:
        kernel_halt();
        break;
    case LINUX_REBOOT_CMD_POWER_OFF:
        kernel_power_off();
        break;
    case LINUX_REBOOT_CMD_RESTART2:
        if (strncpy_from_user(buffer, arg, sizeof(buffer) - 1) < 0) ret = -EFAULT;
        else {
            buffer[sizeof(buffer) - 1] = '\0';
            kernel_restart(buffer);
        }
        break;
    default:
        ret = -EINVAL;
    }
    mutex_unlock(&system_transition_mutex);
    return ret;
}
