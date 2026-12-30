/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/reboot.h>
#include <uacpi/event.h>
#include <uacpi/kernel_api.h>
#include <uacpi/sleep.h>
#include "internal.h"

acpi_status acpi_get_sleep_type_data(u8 state, u8 *type_a, u8 *type_b)
{
    struct acpi_buffer buffer = { ACPI_ALLOCATE_BUFFER, NULL };
    char path[] = "\\_S0_";
    if (state >= ACPI_S_STATE_COUNT || !type_a || !type_b) return AE_BAD_PARAMETER;
    path[3] += state;
    acpi_status status = acpi_evaluate_object_typed(NULL, path, NULL, &buffer, ACPI_TYPE_PACKAGE);
    if (ACPI_FAILURE(status)) return status;
    union acpi_object *obj = buffer.pointer;
    union acpi_object *values = obj->package.elements;
    if (!obj->package.count || values[0].type != ACPI_TYPE_INTEGER ||
        (obj->package.count > 1 && values[1].type != ACPI_TYPE_INTEGER)) {
        status = AE_TYPE;
    } else {
        *type_a = (u8)values[0].integer.value;
        *type_b = obj->package.count == 1 ? (u8)(values[0].integer.value >> 8) :
                                           (u8)values[1].integer.value;
    }
    ACPI_FREE(obj);
    return status;
}

acpi_status acpi_enter_sleep_state_prep(u8 state)
{
    return acpi_result(uacpi_prepare_for_sleep_state((uacpi_sleep_state)state));
}
EXPORT_SYMBOL(acpi_enter_sleep_state_prep);

acpi_status acpi_enter_sleep_state(u8 state)
{
    return acpi_result(uacpi_enter_sleep_state((uacpi_sleep_state)state));
}
EXPORT_SYMBOL(acpi_enter_sleep_state);

acpi_status acpi_leave_sleep_state_prep(u8 state)
{
    return acpi_result(uacpi_prepare_for_wake_from_sleep_state((uacpi_sleep_state)state));
}
EXPORT_SYMBOL(acpi_leave_sleep_state_prep);

acpi_status acpi_leave_sleep_state(u8 state)
{
    return acpi_result(uacpi_wake_from_sleep_state((uacpi_sleep_state)state));
}
EXPORT_SYMBOL(acpi_leave_sleep_state);

acpi_status acpi_disable_all_gpes(void)
{
    return acpi_result(uacpi_disable_all_gpes());
}

void acpi_os_wait_events_complete(void)
{
    uacpi_kernel_wait_for_work_completion();
}

static int acpi_power_off_prepare(struct sys_off_data *data)
{
    (void)data;
    acpi_status status = acpi_enter_sleep_state_prep(ACPI_STATE_S5);
    if (ACPI_FAILURE(status)) pr_warn("ACPI: S5 preparation failed (%u)\n", status);
    acpi_disable_all_gpes();
    acpi_os_wait_events_complete();
    return NOTIFY_DONE;
}

static int acpi_power_off(struct sys_off_data *data)
{
    (void)data;
    local_irq_disable();
    acpi_enter_sleep_state(ACPI_STATE_S5);
    return NOTIFY_DONE;
}

static int __init acpi_sleep_init(void)
{
    u8 type_a, type_b;
    if (!acpi_bus_initialized() ||
        ACPI_FAILURE(acpi_get_sleep_type_data(ACPI_STATE_S5, &type_a, &type_b))) return 0;

    struct sys_off_handler *prep = register_sys_off_handler(SYS_OFF_MODE_POWER_OFF_PREPARE,
        SYS_OFF_PRIO_FIRMWARE, acpi_power_off_prepare, NULL);
    if (IS_ERR(prep)) return PTR_ERR(prep);
    struct sys_off_handler *off = register_sys_off_handler(SYS_OFF_MODE_POWER_OFF,
        SYS_OFF_PRIO_FIRMWARE, acpi_power_off, NULL);
    if (IS_ERR(off)) {
        unregister_sys_off_handler(prep);
        return PTR_ERR(off);
    }
    struct sys_off_handler *restart = register_sys_off_handler(SYS_OFF_MODE_RESTART_PREPARE,
        SYS_OFF_PRIO_FIRMWARE, acpi_power_off_prepare, NULL);
    return IS_ERR(restart) ? PTR_ERR(restart) : 0;
}
subsys_initcall(acpi_sleep_init);
