/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Linux-compatible suspend-to-idle coordinator.
 *
 * The coordinator owns the system-wide freeze state.  It lets the normal
 * scheduler retire user tasks, flushes mounted storage, enables
 * firmware-declared wake GPEs, and lets the existing ACPI service thread sleep
 * in the architectural idle path until a wake interrupt arrives. Deep S3 needs
 * a resume trampoline and device
 * power callbacks that are not present in this kernel, so it is never claimed
 * through the Linux mem_sleep or state interfaces.
 */
#include <reliefnt/console.h>
#include <reliefnt/kthread.h>
#include <reliefnt/power.h>
#include <reliefnt/power_supply.h>
#include <reliefnt/sched.h>
#include <reliefnt/storage.h>
#include <linux/errno.h>
#include <uacpi/event.h>
#include <uacpi/internal/event.h>
#include <uacpi/sleep.h>
#include <uacpi/uacpi.h>

enum power_sleep_phase {
    POWER_SLEEP_IDLE,
    POWER_SLEEP_REQUESTED,
    POWER_SLEEPING,
};

static volatile uint32_t sleep_phase = POWER_SLEEP_IDLE;
static volatile uint32_t wake_pending;
static volatile uint32_t sleep_initialized;
static volatile uint32_t sleep_service_ready;

static void sleep_abort(const char *stage, int error);

static bool acpi_gpe_status_ok(uacpi_status status)
{
    /* Hardware-reduced ACPI legitimately has no GPE blocks. */
    return status == UACPI_STATUS_OK || status == UACPI_STATUS_NOT_FOUND;
}

static bool text_equals(const void *buffer, uint32_t length, const char *word)
{
    const char *bytes = buffer;
    uint32_t word_length = (uint32_t)__builtin_strlen(word);
    if (length && bytes[length - 1] == '\n')
        --length;
    if (!length || length != word_length)
        return false;
    return !__builtin_memcmp(bytes, word, word_length);
}

static int copy_text_range(const char *text, uint64_t offset, void *buffer,
                           uint32_t capacity, uint32_t *written)
{
    uint32_t length = (uint32_t)__builtin_strlen(text);
    *written = 0;
    if (!capacity || offset >= length)
        return 0;
    uint32_t count = length - (uint32_t)offset;
    if (count > capacity)
        count = capacity;
    __builtin_memcpy(buffer, text + offset, count);
    *written = count;
    return 0;
}

void power_sleep_init(void)
{
    if (__atomic_exchange_n(&sleep_initialized, 1, __ATOMIC_ACQ_REL) == 0) {
        __atomic_store_n(&sleep_phase, POWER_SLEEP_IDLE, __ATOMIC_RELEASE);
        __atomic_store_n(&wake_pending, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&sleep_service_ready, 0, __ATOMIC_RELEASE);
    }
}

void power_sleep_set_available(bool available)
{
    __atomic_store_n(&sleep_service_ready, available ? 1u : 0u, __ATOMIC_RELEASE);
    if (!available && __atomic_load_n(&sleep_phase, __ATOMIC_ACQUIRE) != POWER_SLEEP_IDLE)
        sleep_abort("ACPI service unavailable", -LINUX_ENODEV);
}

bool power_user_tasks_frozen(void)
{
    return __atomic_load_n(&sleep_phase, __ATOMIC_ACQUIRE) != POWER_SLEEP_IDLE;
}

void power_notify_wake(void)
{
    if (__atomic_load_n(&sleep_phase, __ATOMIC_ACQUIRE) != POWER_SLEEPING)
        return;
    __atomic_store_n(&wake_pending, 1, __ATOMIC_RELEASE);
    /* The ACPI worker is the owner of the sleep state and is woken through
     * the same path used by an SCI battery notification. */
    acpi_power_wake();
}

static void sleep_abort(const char *stage, int error)
{
    console_warn("[power] suspend-to-idle %s failed rc=%d\n", stage, error);
    __atomic_store_n(&wake_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sleep_phase, POWER_SLEEP_IDLE, __ATOMIC_RELEASE);
    sched_request_reschedule_all_online();
}

int power_sleep_service(void)
{
    if (__atomic_load_n(&sleep_phase, __ATOMIC_ACQUIRE) != POWER_SLEEP_REQUESTED)
        return 0;

    int rc = storage_sync_all();
    if (rc < 0) {
        sleep_abort("storage sync", rc);
        return 1;
    }

    /* Linux suspend-to-idle remains in ACPI S0. It does not write SLP_EN or
     * execute the S3-only _PTS/_WAK transition. Mask runtime GPEs, clear stale
     * status, then arm only firmware-declared wake GPEs. */
    uacpi_status status = uacpi_disable_all_gpes();
    if (acpi_gpe_status_ok(status))
        status = uacpi_clear_all_events();
    __atomic_store_n(&wake_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sleep_phase, POWER_SLEEPING, __ATOMIC_RELEASE);
    if (acpi_gpe_status_ok(status))
        status = uacpi_enable_all_wake_gpes();
    if (!acpi_gpe_status_ok(status)) {
        (void)uacpi_enable_all_runtime_gpes();
        sleep_abort("wake GPE setup", -(int)status);
        return 1;
    }

    console_info("[power] suspend-to-idle entered\n");
    sched_request_reschedule_all_online();

    while (!__atomic_load_n(&wake_pending, __ATOMIC_ACQUIRE) &&
           !kthread_should_stop()) {
        if (kthread_sleep_until(UINT64_MAX))
            break;
    }

    status = uacpi_disable_all_gpes();
    if (acpi_gpe_status_ok(status))
        (void)uacpi_clear_all_events();
    if (acpi_gpe_status_ok(status))
        status = uacpi_enable_all_runtime_gpes();
    if (!acpi_gpe_status_ok(status))
        console_warn("[power] suspend-to-idle wake cleanup failed status=%d\n", -(int)status);

    __atomic_store_n(&wake_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&sleep_phase, POWER_SLEEP_IDLE, __ATOMIC_RELEASE);
    sched_request_reschedule_all_online();
    console_info("[power] suspend-to-idle resumed\n");
    return 1;
}

int power_sleep_state_read(char *buffer, uint32_t capacity, uint32_t *written)
{
    /* hibernate and deep S3 are intentionally absent from the advertised
     * list. Linux user space therefore selects the supported mem_sleep mode. */
    return copy_text_range("freeze mem\n", 0, buffer, capacity, written);
}

int power_sleep_state_write(const void *buffer, uint32_t length, uint32_t *written)
{
    *written = 0;
    if (!buffer || !length || length > 32)
        return -LINUX_EINVAL;
    if (!__atomic_load_n(&sleep_service_ready, __ATOMIC_ACQUIRE))
        return -LINUX_ENODEV;
    if (!text_equals(buffer, length, "freeze") && !text_equals(buffer, length, "mem"))
        return -LINUX_EOPNOTSUPP;
    uint32_t expected = POWER_SLEEP_IDLE;
    if (!__atomic_compare_exchange_n(&sleep_phase, &expected, POWER_SLEEP_REQUESTED,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return -LINUX_EBUSY;
    *written = length;
    acpi_power_wake();
    sched_request_reschedule_all_online();
    return 0;
}

int power_mem_sleep_read(char *buffer, uint32_t capacity, uint32_t *written)
{
    return copy_text_range("[s2idle]\n", 0, buffer, capacity, written);
}

int power_mem_sleep_write(const void *buffer, uint32_t length, uint32_t *written)
{
    *written = 0;
    if (!buffer || !length || length > 32)
        return -LINUX_EINVAL;
    if (!text_equals(buffer, length, "s2idle"))
        return -LINUX_EOPNOTSUPP;
    *written = length;
    return 0;
}

int power_disk_state_read(char *buffer, uint32_t capacity, uint32_t *written)
{
    return copy_text_range("[none]\n", 0, buffer, capacity, written);
}

int power_disk_state_write(const void *buffer, uint32_t length, uint32_t *written)
{
    *written = 0;
    if (!buffer || !length || length > 32)
        return -LINUX_EINVAL;
    if (!text_equals(buffer, length, "none"))
        return -LINUX_EOPNOTSUPP;
    *written = length;
    return 0;
}

bool power_sysfs_key(const char *path)
{
    return path && (!__builtin_strcmp(path, "/sys/power/state") ||
                    !__builtin_strcmp(path, "/sys/power/mem_sleep") ||
                    !__builtin_strcmp(path, "/sys/power/disk"));
}

int power_sysfs_read(const char *path, uint64_t offset, void *buffer, uint32_t capacity,
                     uint32_t *written)
{
    char text[32];
    uint32_t length = 0;
    int rc;
    if (!path || (!buffer && capacity))
        return -LINUX_EINVAL;
    if (!__builtin_strcmp(path, "/sys/power/state"))
        rc = power_sleep_state_read(text, sizeof(text), &length);
    else if (!__builtin_strcmp(path, "/sys/power/mem_sleep"))
        rc = power_mem_sleep_read(text, sizeof(text), &length);
    else if (!__builtin_strcmp(path, "/sys/power/disk"))
        rc = power_disk_state_read(text, sizeof(text), &length);
    else
        return -LINUX_ENOENT;
    if (rc)
        return rc;
    text[length] = 0;
    return copy_text_range(text, offset, buffer, capacity, written);
}

int power_sysfs_write(const char *path, uint64_t offset, const void *buffer, uint32_t length,
                      uint32_t *written)
{
    (void)offset;
    if (!path)
        return -LINUX_EINVAL;
    if (!__builtin_strcmp(path, "/sys/power/state"))
        return power_sleep_state_write(buffer, length, written);
    if (!__builtin_strcmp(path, "/sys/power/mem_sleep"))
        return power_mem_sleep_write(buffer, length, written);
    if (!__builtin_strcmp(path, "/sys/power/disk"))
        return power_disk_state_write(buffer, length, written);
    return -LINUX_ENOENT;
}

int power_sysfs_permissions(const char *path, struct reliefos_permissions *value)
{
    if (!power_sysfs_key(path) || !value)
        return -LINUX_ENOENT;
    *value = (struct reliefos_permissions){0644, 0, 0};
    return 0;
}
