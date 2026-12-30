/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/slab.h>
#include <acpi/uacpi.h>
#include "internal.h"

/* The same PowerResource may be in several devices' _PRx packages. */
struct acpi_power_resource {
    struct list_head list_node;
    acpi_handle handle;
    u16 order;
    u8 system_level;
    unsigned int users, ref_count;
};

struct acpi_power_resource_entry {
    struct list_head node;
    struct acpi_power_resource *resource;
    bool enabled;
};

static LIST_HEAD(acpi_power_resource_list);
static DEFINE_MUTEX(acpi_power_resource_lock);

static bool resource_on(struct acpi_power_resource *res)
{
    unsigned long long status;
    if (ACPI_SUCCESS(acpi_evaluate_integer(res->handle, "_STA", NULL, &status)))
        return status & 1;
    return res->ref_count > 0;
}

static int resource_add(struct list_head *head, acpi_handle handle)
{
    struct acpi_power_resource_entry *entry;
    struct acpi_power_resource *res;
    struct list_head *pos;
    list_for_each_entry(entry, head, node)
        if (entry->resource->handle == handle)
            return 0;
    entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry)
        return -ENOMEM;
    list_for_each_entry(res, &acpi_power_resource_list, list_node)
        if (res->handle == handle)
            goto found;
    uacpi_object *object;
    if (uacpi_eval_simple_typed(handle, NULL, UACPI_OBJECT_POWER_RESOURCE_BIT, &object)) {
        kfree(entry);
        return -ENODEV;
    }
    uacpi_power_resource_info info;
    uacpi_status status = uacpi_object_get_power_resource_info(object, &info);
    uacpi_object_unref(object);
    if (status) {
        kfree(entry);
        return -EINVAL;
    }
    res = kzalloc(sizeof(*res), GFP_KERNEL);
    if (!res) {
        kfree(entry);
        return -ENOMEM;
    }
    res->handle = handle;
    res->order = info.resource_order;
    res->system_level = info.system_level;
    list_add_tail(&res->list_node, &acpi_power_resource_list);
found:
    entry->resource = res;
    res->users++;
    list_for_each(pos, head)
        if (list_entry(pos, struct acpi_power_resource_entry, node)->resource->order > res->order)
            break;
    list_add_tail(&entry->node, pos);
    return 0;
}

void acpi_free_power_resources(struct list_head *head)
{
    struct acpi_power_resource_entry *entry, *tmp;
    mutex_lock(&acpi_power_resource_lock);
    list_for_each_entry_safe(entry, tmp, head, node) {
        struct acpi_power_resource *res = entry->resource;
        list_del(&entry->node);
        if (entry->enabled)
            res->ref_count--;
        if (!--res->users) {
            list_del(&res->list_node);
            kfree(res);
        }
        kfree(entry);
    }
    mutex_unlock(&acpi_power_resource_lock);
}

int acpi_extract_power_resources(struct acpi_device *adev, char *method, struct list_head *head)
{
    uacpi_object *obj;
    uacpi_object_array pkg;
    int ret = -EINVAL;
    if (uacpi_eval_simple_typed(adev->handle, method, UACPI_OBJECT_PACKAGE_BIT, &obj))
        return -ENOENT;
    if (uacpi_object_get_package(obj, &pkg))
        goto out;
    mutex_lock(&acpi_power_resource_lock);
    for (unsigned int i = 0; i < pkg.count; i++) {
        uacpi_namespace_node *target;
        if (uacpi_object_resolve_as_aml_namepath(pkg.objects[i], adev->handle, &target)) {
            ret = -EINVAL;
            break;
        }
        ret = resource_add(head, target);
        if (ret)
            break;
    }
    mutex_unlock(&acpi_power_resource_lock);
    if (ret)
        acpi_free_power_resources(head);
out:
    uacpi_object_unref(obj);
    return ret;
}

bool acpi_power_list_state(struct list_head *head)
{
    struct acpi_power_resource_entry *entry;
    bool on = !list_empty(head);
    mutex_lock(&acpi_power_resource_lock);
    list_for_each_entry(entry, head, node) {
        if (!resource_on(entry->resource)) {
            on = false;
            break;
        }
    }
    mutex_unlock(&acpi_power_resource_lock);
    return on;
}

static int switch_resource(struct acpi_power_resource_entry *entry, bool on, bool initialize)
{
    struct acpi_power_resource *res = entry->resource;
    if (entry->enabled == on)
        return 0;
    if (on) {
        if (!res->ref_count && !initialize && !resource_on(res) &&
            ACPI_FAILURE(acpi_evaluate_object(res->handle, "_ON", NULL, NULL)))
            return -EIO;
        res->ref_count++;
    } else {
        if (res->ref_count == 1 &&
            ACPI_FAILURE(acpi_evaluate_object(res->handle, "_OFF", NULL, NULL)))
            return -EIO;
        res->ref_count--;
    }
    entry->enabled = on;
    return 0;
}

int acpi_power_on_list(struct list_head *head, bool initialize)
{
    struct acpi_power_resource_entry *entry;
    int ret = 0;
    mutex_lock(&acpi_power_resource_lock);
    list_for_each_entry(entry, head, node) {
        ret = switch_resource(entry, true, initialize);
        if (ret) {
            for (struct list_head *p = entry->node.prev; p != head; p = p->prev)
                switch_resource(list_entry(p, struct acpi_power_resource_entry, node), false, false);
            break;
        }
    }
    mutex_unlock(&acpi_power_resource_lock);
    return ret;
}

int acpi_power_off_list(struct list_head *head)
{
    struct acpi_power_resource_entry *entry;
    int ret = 0;
    mutex_lock(&acpi_power_resource_lock);
    list_for_each_entry_reverse(entry, head, node) {
        ret = switch_resource(entry, false, false);
        if (ret) {
            for (struct list_head *p = entry->node.next; p != head; p = p->next)
                switch_resource(list_entry(p, struct acpi_power_resource_entry, node), true, false);
            break;
        }
    }
    mutex_unlock(&acpi_power_resource_lock);
    return ret;
}
