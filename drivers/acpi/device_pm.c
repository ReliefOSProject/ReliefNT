/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include "internal.h"

static DEFINE_MUTEX(acpi_device_power_lock);

int acpi_device_get_power(struct acpi_device *adev, int *state)
{
    if (!adev || !state)
        return -EINVAL;
    struct acpi_device *parent = acpi_dev_parent(adev);
    struct acpi_device_power *power = &adev->power;
    if (!adev->flags.power_manageable) {
        *state = parent && parent->flags.power_manageable ? parent->power.state : ACPI_STATE_D0;
        return 0;
    }
    int current_state = ACPI_STATE_UNKNOWN;
    if (power->flags.power_resources) {
        current_state = ACPI_STATE_D3_COLD;
        for (int i = ACPI_STATE_D0; i <= ACPI_STATE_D3_HOT; i++) {
            if (acpi_power_list_state(&power->states[i].resources)) {
                current_state = i;
                break;
            }
        }
    }
    if (power->flags.explicit_get) {
        unsigned long long value;
        if (ACPI_FAILURE(acpi_evaluate_integer(adev->handle, "_PSC", NULL, &value)))
            return -ENODEV;
        if (value > ACPI_STATE_D3_COLD)
            return -EIO;
        if (current_state == ACPI_STATE_UNKNOWN || (int)value > current_state)
            current_state = value;
    }
    *state = current_state == ACPI_STATE_UNKNOWN ? power->state : current_state;
    return 0;
}
EXPORT_SYMBOL_GPL(acpi_device_get_power);

void acpi_bus_init_power(struct acpi_device *adev)
{
    struct acpi_device_power *power = &adev->power;
    power->state = ACPI_STATE_D0;
    for (int i = 0; i < ACPI_D_STATE_COUNT; i++)
        INIT_LIST_HEAD(&power->states[i].resources);
    if (!acpi_has_method(adev->handle, "_PS0") && !acpi_has_method(adev->handle, "_PR0"))
        return;
    adev->flags.power_manageable = 1;
    unsigned long long dsc = ACPI_STATE_D0;
    if (ACPI_SUCCESS(acpi_evaluate_integer(adev->handle, "_DSC", NULL, &dsc)) &&
        dsc < ACPI_D_STATE_COUNT)
        power->state_for_enumeration = dsc;
    power->flags.explicit_get = acpi_has_method(adev->handle, "_PSC");
    power->flags.inrush_current = acpi_has_method(adev->handle, "_IRC");
    power->flags.dsw_present = acpi_has_method(adev->handle, "_DSW");
    for (int i = ACPI_STATE_D0; i <= ACPI_STATE_D3_HOT; i++) {
        char method[] = "_PS0";
        struct acpi_device_power_state *ps = power->states + i;
        method[3] += i;
        ps->flags.explicit_set = acpi_has_method(adev->handle, method);
        method[2] = 'R';
        if (!acpi_extract_power_resources(adev, method, &ps->resources))
            power->flags.power_resources = 1;
        ps->flags.valid = ps->flags.explicit_set || !list_empty(&ps->resources);
        ps->power = ps->latency = -1;
    }
    power->states[ACPI_STATE_D0].flags.valid = 1;
    power->states[ACPI_STATE_D0].power = 100;
    power->states[ACPI_STATE_D3_HOT].flags.valid = 1;
    power->states[ACPI_STATE_D3_COLD].flags.valid = power->flags.power_resources;
    power->states[ACPI_STATE_D3_COLD].power = 0;
    if (acpi_device_get_power(adev, &power->state))
        power->state = ACPI_STATE_UNKNOWN;
    if (power->state < ACPI_D_STATE_COUNT)
        acpi_power_on_list(&power->states[power->state].resources, true);
}

void acpi_bus_free_power(struct acpi_device *adev)
{
    if (adev->flags.power_manageable)
        for (int i = 0; i < ACPI_D_STATE_COUNT; i++)
            acpi_free_power_resources(&adev->power.states[i].resources);
}

static int acpi_dev_pm_explicit_set(struct acpi_device *adev, int state)
{
    if (state == ACPI_STATE_D3_COLD)
        state = ACPI_STATE_D3_HOT;
    if (!adev->power.states[state].flags.explicit_set)
        return 0;
    char method[] = "_PS0";
    method[3] += state;
    return ACPI_SUCCESS(acpi_evaluate_object(adev->handle, method, NULL, NULL)) ? 0 : -ENODEV;
}

static int set_power(struct acpi_device *adev, int state, bool explicit)
{
    struct acpi_device_power *power = &adev->power;
    int old = power->state;
    struct acpi_device *parent = acpi_dev_parent(adev);
    int ret;
    if (state == ACPI_STATE_D3_COLD && !power->states[state].flags.valid)
        state = ACPI_STATE_D3_HOT;
    if (!power->states[state].flags.valid)
        return -ENODEV;
    if (state == old)
        return 0;
    if (explicit && parent && !power->flags.ignore_parent && parent->flags.power_manageable &&
        parent->power.state != ACPI_STATE_UNKNOWN && state < parent->power.state)
        return -ENODEV;
    if (explicit && old != ACPI_STATE_UNKNOWN && old > state && state != ACPI_STATE_D0)
        return -ENODEV;

    /* _PS0 runs with power applied. Lower-power methods run before removing it. */
    if (explicit && state != ACPI_STATE_D0) {
        ret = acpi_dev_pm_explicit_set(adev, state);
        if (ret)
            return ret;
    }
    ret = acpi_power_on_list(&power->states[state].resources, false);
    if (ret)
        goto undo_method;
    if (explicit && state == ACPI_STATE_D0) {
        ret = acpi_dev_pm_explicit_set(adev, state);
        if (ret)
            goto undo_power;
    }
    if (old < ACPI_D_STATE_COUNT) {
        ret = acpi_power_off_list(&power->states[old].resources);
        if (ret)
            goto undo_power;
    }
    power->state = state;
    power->flags.power_removed = state == ACPI_STATE_D3_COLD;
    return 0;
undo_power:
    acpi_power_off_list(&power->states[state].resources);
undo_method:
    if (explicit && old < ACPI_D_STATE_COUNT)
        acpi_dev_pm_explicit_set(adev, old);
    return ret;
}

int acpi_device_set_power(struct acpi_device *adev, int state)
{
    if (state < 0 || state >= ACPI_D_STATE_COUNT)
        return -EINVAL;
    if (!adev || !adev->flags.power_manageable)
        return -ENODEV;
    mutex_lock(&acpi_device_power_lock);
    int ret = set_power(adev, state, true);
    mutex_unlock(&acpi_device_power_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(acpi_device_set_power);

int acpi_device_update_power(struct acpi_device *adev, int *state_p)
{
    int state;
    mutex_lock(&acpi_device_power_lock);
    int ret = acpi_device_get_power(adev, &state);
    if (!ret && adev->flags.power_manageable)
        ret = state == ACPI_STATE_UNKNOWN ? set_power(adev, ACPI_STATE_D0, true)
                                          : set_power(adev, state, false);
    if (!ret && state_p)
        *state_p = adev->flags.power_manageable ? adev->power.state : state;
    mutex_unlock(&acpi_device_power_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(acpi_device_update_power);

int acpi_device_fix_up_power(struct acpi_device *adev)
{
    int ret = 0;
    if (!adev)
        return -EINVAL;
    mutex_lock(&acpi_device_power_lock);
    if (!adev->power.flags.power_resources && !adev->power.flags.explicit_get &&
        adev->power.state == ACPI_STATE_D0)
        ret = acpi_dev_pm_explicit_set(adev, ACPI_STATE_D0);
    mutex_unlock(&acpi_device_power_lock);
    return ret;
}
EXPORT_SYMBOL_GPL(acpi_device_fix_up_power);

bool acpi_bus_power_manageable(acpi_handle handle)
{
    struct acpi_device *adev = acpi_fetch_acpi_dev(handle);
    return adev && adev->flags.power_manageable;
}
EXPORT_SYMBOL(acpi_bus_power_manageable);

int acpi_bus_set_power(acpi_handle handle, int state)
{
    struct acpi_device *adev = acpi_get_acpi_dev(handle);
    if (!adev)
        return -ENODEV;
    int ret = acpi_device_set_power(adev, state);
    acpi_dev_put(adev);
    return ret;
}
EXPORT_SYMBOL(acpi_bus_set_power);

static int acpi_dev_pm_full_power(struct acpi_device *adev)
{
    return adev && adev->flags.power_manageable ? acpi_device_set_power(adev, ACPI_STATE_D0) : 0;
}

static int acpi_dev_pm_low_power(struct device *dev)
{
    struct acpi_device *adev = ACPI_COMPANION(dev);
    if (!adev || !adev->flags.power_manageable) return 0;
    int target = ACPI_STATE_D3_COLD;
    if (dev->power.can_wakeup && dev->power.should_wakeup) {
        unsigned long long wake;
        if (ACPI_SUCCESS(acpi_evaluate_integer(adev->handle, "_S0W", NULL, &wake)) &&
            wake < ACPI_D_STATE_COUNT)
            target = wake;
        else
            target = ACPI_STATE_D3_HOT;
    }
    while (target > ACPI_STATE_D0 && !adev->power.states[target].flags.valid) target--;
    return acpi_device_set_power(adev, target);
}

int acpi_subsys_runtime_suspend(struct device *dev)
{
    int ret = pm_generic_runtime_suspend(dev);
    if (ret) return ret;
    ret = acpi_dev_pm_low_power(dev);
    if (ret) pm_generic_runtime_resume(dev);
    return ret;
}
EXPORT_SYMBOL_GPL(acpi_subsys_runtime_suspend);

int acpi_subsys_runtime_resume(struct device *dev)
{
    int ret = acpi_dev_pm_full_power(ACPI_COMPANION(dev));
    return ret ? ret : pm_generic_runtime_resume(dev);
}
EXPORT_SYMBOL_GPL(acpi_subsys_runtime_resume);

static struct dev_pm_domain acpi_general_pm_domain = {
    .ops = {
        RUNTIME_PM_OPS(acpi_subsys_runtime_suspend, acpi_subsys_runtime_resume, pm_generic_runtime_idle)
    },
    .detach = acpi_dev_pm_detach,
};

void acpi_dev_pm_detach(struct device *dev, bool power_off)
{
    if (dev->pm_domain != &acpi_general_pm_domain) return;
    pm_runtime_barrier(dev);
    dev_pm_domain_set(dev, NULL);
    if (power_off) acpi_dev_pm_low_power(dev);
}
EXPORT_SYMBOL_GPL(acpi_dev_pm_detach);

/** @brief Only the first physical device sharing a firmware node owns its power resources. */
int acpi_dev_pm_attach(struct device *dev, bool power_on)
{
    static const struct acpi_device_id fans[] = {
        { .id = "PNP0C0B" }, { .id = "INT3404" }, { .id = "INTC1044" }, { .id = "INTC1048" },
        { .id = "INTC1063" }, { .id = "INTC106A" }, { .id = "INTC10A2" }, { }
    };
    struct acpi_device *adev = ACPI_COMPANION(dev);
    if (!adev || !acpi_match_device_ids(adev, fans) || acpi_get_first_physical_node(adev) != dev)
        return 0;
    if (power_on) acpi_dev_pm_full_power(adev);
    dev_pm_domain_set(dev, &acpi_general_pm_domain);
    return 1;
}
EXPORT_SYMBOL_GPL(acpi_dev_pm_attach);
