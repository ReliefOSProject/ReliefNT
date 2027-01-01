/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/wait.h>
#include <reliefnt/sched.h>
#include <reliefnt/storage.h>
#include <asm/acpi.h>

enum suspend_phase {
    SUSPEND_AWAKE,
    SUSPEND_WAITING,
    SUSPEND_WOKEN,
};

static enum suspend_phase suspend_phase;
static DECLARE_WAIT_QUEUE_HEAD(suspend_wait);

/** @copydoc pm_system_userspace_frozen */
bool pm_system_userspace_frozen(void)
{
    return __atomic_load_n(&suspend_phase, __ATOMIC_ACQUIRE) != SUSPEND_AWAKE;
}

/** @copydoc pm_system_wakeup */
void pm_system_wakeup(void)
{
    enum suspend_phase expected = SUSPEND_WAITING;
    if (__atomic_compare_exchange_n(&suspend_phase, &expected, SUSPEND_WOKEN,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        wake_up(&suspend_wait);
}

/** @brief Suspend in S0 until a pending wake event allows user tasks to run. */
static int suspend_to_idle(void)
{
    if (!mutex_trylock(&system_transition_mutex)) return -EBUSY;

    /* Flush native storage before freezing userspace. No device or storage
     * writer is held across the suspend wait. */
    int rc = storage_sync_all();
    if (rc) goto unlock;
    storage_release_task_io(sched_current_pid());

    __atomic_store_n(&suspend_phase, SUSPEND_WAITING, __ATOMIC_RELEASE);
    unsigned int acpi_events = acpi_s2idle_prepare();
    sched_request_reschedule_all_online();
    pr_info("PM: suspend entry (s2idle)\n");

    /* The write returns after resume, as with the Linux /sys/power ABI.
     * The wait queue releases execution ownership and preserves wakeups that
     * arrive before the writer parks. Kernel workers can still service I/O. */
    rc = wait_event_killable(suspend_wait,
        __atomic_load_n(&suspend_phase, __ATOMIC_ACQUIRE) == SUSPEND_WOKEN);

    acpi_s2idle_restore(acpi_events);
    __atomic_store_n(&suspend_phase, SUSPEND_AWAKE, __ATOMIC_RELEASE);
    sched_request_reschedule_all_online();
    pr_info("PM: suspend exit\n");
unlock:
    mutex_unlock(&system_transition_mutex);
    return rc;
}

/** @brief Match one complete sysfs value with an optional trailing newline. */
static bool value_is(const char *buf, size_t count, const char *value)
{
    if (count && buf[count - 1] == '\n') --count;
    return count == strlen(value) && !memcmp(buf, value, count);
}

/** @brief Report the supported system sleep states. */
static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    (void)kobj;
    (void)attr;
    return sysfs_emit(buf, "freeze mem\n");
}

/** @brief Enter suspend-to-idle through either Linux sysfs spelling. */
static ssize_t state_store(struct kobject *kobj, struct kobj_attribute *attr,
                           const char *buf, size_t count)
{
    (void)kobj;
    (void)attr;
    if (!capable(CAP_SYS_BOOT)) return -EPERM;
    if (!value_is(buf, count, "freeze") && !value_is(buf, count, "mem")) return -EINVAL;
    int rc = suspend_to_idle();
    return rc ? (ssize_t)rc : (ssize_t)count;
}

/** @brief Report the only supported interpretation of state=mem. */
static ssize_t mem_sleep_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
    (void)kobj;
    (void)attr;
    return sysfs_emit(buf, "[s2idle]\n");
}

/** @brief Accept the supported mem sleep mode without changing policy. */
static ssize_t mem_sleep_store(struct kobject *kobj, struct kobj_attribute *attr,
                               const char *buf, size_t count)
{
    (void)kobj;
    (void)attr;
    if (!capable(CAP_SYS_BOOT)) return -EPERM;
    return value_is(buf, count, "s2idle") ? (ssize_t)count : -EINVAL;
}

static struct kobj_attribute state_attr = __ATTR_RW(state);
static struct kobj_attribute mem_sleep_attr = __ATTR_RW(mem_sleep);
static struct attribute *suspend_attrs[] = {
    &state_attr.attr,
    &mem_sleep_attr.attr,
    NULL,
};
static const struct attribute_group suspend_attr_group = { .attrs = suspend_attrs };

/** @brief Install the sleep controls into the Linux-style sysfs hierarchy. */
static int __init suspend_init(void)
{
    struct kobject *power = kobject_create_and_add("power", NULL);
    if (!power) return -ENOMEM;
    int rc = sysfs_create_group(power, &suspend_attr_group);
    if (rc) kobject_put(power);
    return rc;
}
subsys_initcall(suspend_init);
