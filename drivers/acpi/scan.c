/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sprintf.h>
#include <linux/printk.h>
#include <acpi/uacpi.h>
#include <uacpi/namespace.h>
#include <uacpi/utilities.h>
#include "internal.h"

static DEFINE_MUTEX(acpi_scan_lock);

const char *acpi_device_hid(struct acpi_device *adev)
{
    struct acpi_hardware_id *id = list_first_entry_or_null(&adev->pnp.ids,
                                                           struct acpi_hardware_id, list);
    return id ? id->id : "device";
}
EXPORT_SYMBOL(acpi_device_hid);

static int acpi_handle_match(struct device *dev, const void *data)
{
    return to_acpi_device(dev)->handle == data;
}

/** @brief Return an ACPI device with a reference to be dropped by acpi_dev_put(). */
struct acpi_device *acpi_get_acpi_dev(acpi_handle handle)
{
    if (!handle) return NULL;
    struct device *dev = bus_find_device(&acpi_bus_type, NULL, handle, acpi_handle_match);
    return dev ? to_acpi_device(dev) : NULL;
}
EXPORT_SYMBOL_GPL(acpi_get_acpi_dev);

/** @brief Borrow the device while the caller protects namespace lifetime. */
struct acpi_device *acpi_fetch_acpi_dev(acpi_handle handle)
{
    struct acpi_device *adev = acpi_get_acpi_dev(handle);
    acpi_dev_put(adev);
    return adev;
}
EXPORT_SYMBOL_GPL(acpi_fetch_acpi_dev);

struct acpi_match_info {
    const char *hid, *uid;
    s64 hrv;
};

static int acpi_match_hid_uid(struct device *dev, const void *data)
{
    struct acpi_device *adev = to_acpi_device(dev);
    const struct acpi_match_info *match = data;
    if (!acpi_device_is_present(adev)) return 0;
    if (match->uid && (!adev->pnp.unique_id || strcmp(adev->pnp.unique_id, match->uid))) return 0;
    struct acpi_hardware_id *id;
    list_for_each_entry(id, &adev->pnp.ids, list) {
        if (strcmp(id->id, match->hid)) continue;
        if (match->hrv < 0) return 1;
        uacpi_u64 revision;
        return !uacpi_eval_simple_integer(adev->handle, "_HRV", &revision) &&
               revision == (u64)match->hrv;
    }
    return 0;
}

struct acpi_device *acpi_dev_get_next_match_dev(struct acpi_device *adev, const char *hid,
                                               const char *uid, s64 hrv)
{
    struct acpi_match_info match = { hid, uid, hrv };
    struct device *dev = bus_find_device(&acpi_bus_type, adev ? &adev->dev : NULL,
                                         &match, acpi_match_hid_uid);
    acpi_dev_put(adev);
    return dev ? to_acpi_device(dev) : NULL;
}
EXPORT_SYMBOL(acpi_dev_get_next_match_dev);

struct acpi_device *acpi_dev_get_first_match_dev(const char *hid, const char *uid, s64 hrv)
{
    return acpi_dev_get_next_match_dev(NULL, hid, uid, hrv);
}
EXPORT_SYMBOL(acpi_dev_get_first_match_dev);

struct acpi_child_search {
    u64 address;
    bool check_children;
    struct acpi_device *result;
};

static int acpi_child_by_address(struct device *dev, void *data)
{
    if (dev->bus != &acpi_bus_type) return 0;
    struct acpi_child_search *match = data;
    struct acpi_device *child = to_acpi_device(dev);
    if (!child->pnp.type.bus_address || acpi_device_adr(child) != match->address) return 0;
    if (!match->result || acpi_device_is_present(child)) match->result = child;
    if (!acpi_device_is_present(child)) return 0;
    if (!match->check_children) return 1;
    uacpi_namespace_node *iter = NULL;
    return uacpi_namespace_node_next_typed(child->handle, &iter, UACPI_OBJECT_DEVICE_BIT) ==
           UACPI_STATUS_OK;
}

struct acpi_device *acpi_find_child_device(struct acpi_device *parent, u64 address, bool check_children)
{
    if (!parent) return NULL;
    struct acpi_child_search match = { .address = address, .check_children = check_children };
    device_for_each_child(&parent->dev, &match, acpi_child_by_address);
    return match.result;
}
EXPORT_SYMBOL_GPL(acpi_find_child_device);

int acpi_bus_get_status(struct acpi_device *adev)
{
    uacpi_u32 status = 0x0f;
    if (adev->handle && adev->handle != uacpi_namespace_root() &&
        uacpi_eval_sta(adev->handle, &status) != UACPI_STATUS_OK) return -ENODEV;
    memcpy(&adev->status, &status, sizeof(adev->status));
    if (adev->status.present && !adev->status.enabled) adev->status.functional = 0;
    return 0;
}
EXPORT_SYMBOL(acpi_bus_get_status);

static int acpi_add_id(struct acpi_device *adev, const char *value)
{
    if (!value || !*value || strchr(value, '/') || strchr(value, '\n')) return -EINVAL;
    struct acpi_hardware_id *id;
    list_for_each_entry(id, &adev->pnp.ids, list)
        if (!strcmp(id->id, value)) return 0;
    size_t len = strlen(value) + 1;
    id = kmalloc(sizeof(*id) + len, GFP_KERNEL);
    if (!id) return -ENOMEM;
    id->id = memcpy(id + 1, value, len);
    list_add_tail(&id->list, &adev->pnp.ids);
    return 0;
}

static int acpi_set_pnp_ids(struct acpi_device *adev, uacpi_namespace_node_info *info)
{
    if (!info) {
        strscpy(acpi_device_bid(adev), "ACPI");
        return acpi_add_id(adev, "LNXSYSTM");
    }
    struct acpi_device_pnp *pnp = &adev->pnp;
    memcpy(pnp->bus_id, info->name.text, sizeof(info->name.text));
    for (int i = 3; i && pnp->bus_id[i] == '_'; --i) pnp->bus_id[i] = '\0';
    if (info->flags & UACPI_NS_NODE_INFO_HAS_ADR) {
        pnp->type.bus_address = 1;
        pnp->bus_address = info->adr;
    }
    if (info->flags & UACPI_NS_NODE_INFO_HAS_UID) {
        pnp->unique_id = kmemdup(info->uid.value, info->uid.size, GFP_KERNEL);
        if (!pnp->unique_id) return -ENOMEM;
    }
    int rc = 0;
    if (info->flags & UACPI_NS_NODE_INFO_HAS_HID) {
        pnp->type.hardware_id = 1;
        rc = acpi_add_id(adev, info->hid.value);
    }
    if (info->flags & UACPI_NS_NODE_INFO_HAS_CID)
        for (unsigned int i = 0; !rc && i < info->cid.num_ids; ++i)
            rc = acpi_add_id(adev, info->cid.ids[i].value);
    if (!rc && (info->flags & UACPI_NS_NODE_INFO_HAS_CLS)) rc = acpi_add_id(adev, info->cls.value);
    if (rc) return rc;
    switch (info->type) {
    case UACPI_OBJECT_PROCESSOR:
        adev->device_type = ACPI_BUS_TYPE_PROCESSOR;
        return acpi_add_id(adev, "LNXCPU");
    case UACPI_OBJECT_POWER_RESOURCE:
        adev->device_type = ACPI_BUS_TYPE_POWER;
        return acpi_add_id(adev, "LNXPOWER");
    case UACPI_OBJECT_THERMAL_ZONE:
        adev->device_type = ACPI_BUS_TYPE_THERMAL;
        return acpi_add_id(adev, "LNXTHERM");
    default:
        if (list_empty(&pnp->ids) &&
            (!strcmp(pnp->bus_id, "_SB") || !strcmp(pnp->bus_id, "_TZ")))
            return acpi_add_id(adev, "LNXSYBUS");
        return 0;
    }
}

static void acpi_device_release(struct device *dev)
{
    struct acpi_device *adev = to_acpi_device(dev);
    struct acpi_hardware_id *id, *next;
    list_for_each_entry_safe(id, next, &adev->pnp.ids, list) {
        list_del(&id->list);
        kfree(id);
    }
    acpi_bus_free_power(adev);
    acpi_free_properties(adev);
    kfree(adev->pnp.unique_id);
    kfree(adev);
}

static int acpi_count_instance(struct device *dev, void *data)
{
    struct acpi_device *adev = data;
    struct acpi_device *other = to_acpi_device(dev);
    if (!strcmp(acpi_device_hid(other), acpi_device_hid(adev)) &&
        other->pnp.instance_no >= adev->pnp.instance_no)
        adev->pnp.instance_no = other->pnp.instance_no + 1;
    return 0;
}

static int acpi_add_single_object(uacpi_namespace_node *node)
{
    if (acpi_fetch_acpi_dev(node)) return 0;
    struct acpi_device *adev = kzalloc(sizeof(*adev), GFP_KERNEL);
    if (!adev) return -ENOMEM;
    device_initialize(&adev->dev);
    adev->dev.bus = &acpi_bus_type;
    adev->dev.release = acpi_device_release;
    adev->handle = node;
    INIT_LIST_HEAD(&adev->pnp.ids);
    INIT_LIST_HEAD(&adev->wakeup_list);
    INIT_LIST_HEAD(&adev->del_list);
    INIT_LIST_HEAD(&adev->physical_node_list);
    mutex_init(&adev->physical_node_lock);
    INIT_LIST_HEAD(&adev->data.properties);
    INIT_LIST_HEAD(&adev->data.subnodes);
    fwnode_init(&adev->fwnode, &acpi_device_fwnode_ops);
    device_set_node(&adev->dev, &adev->fwnode);
    uacpi_namespace_node_info *info = NULL;
    int rc = -ENODEV;
    if (node != uacpi_namespace_root()) {
        uacpi_namespace_node *p = uacpi_namespace_node_parent(node);
        while (p) {
            struct acpi_device *parent = acpi_fetch_acpi_dev(p);
            if (parent) {
                adev->dev.parent = &parent->dev;
                break;
            }
            p = uacpi_namespace_node_parent(p);
        }
        if (uacpi_get_namespace_node_info(node, &info) != UACPI_STATUS_OK) goto fail;
    }
    rc = acpi_set_pnp_ids(adev, info);
    if (info) uacpi_free_namespace_node_info(info);
    if (rc) goto fail;
    if (acpi_bus_get_status(adev)) memset(&adev->status, 0, sizeof(adev->status));
    if (acpi_device_is_present(adev)) {
        acpi_init_properties(adev);
        acpi_bus_init_power(adev);
        adev->flags.match_driver = 1;
        adev->flags.initialized = 1;
    }
    bus_for_each_dev(&acpi_bus_type, NULL, adev, acpi_count_instance);
    rc = dev_set_name(&adev->dev, "%s:%02x", acpi_device_hid(adev), adev->pnp.instance_no);
    if (rc) goto fail;
    rc = device_add(&adev->dev);
    if (!rc) return 0;
fail:
    put_device(&adev->dev);
    return rc;
}

static uacpi_iteration_decision acpi_scan_child(void *context, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    int rc = acpi_add_single_object(node);
    if (rc) {
        *(int *)context = rc;
        return rc == -ENOMEM ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

/** @brief Publish each namespace device after its nearest device ancestor. */
int acpi_bus_scan(acpi_handle handle)
{
    mutex_lock(&acpi_scan_lock);
    int rc = acpi_add_single_object(handle);
    if (!rc) {
        uacpi_object_type_bits types = UACPI_OBJECT_DEVICE_BIT | UACPI_OBJECT_PROCESSOR_BIT |
                                       UACPI_OBJECT_THERMAL_ZONE_BIT | UACPI_OBJECT_POWER_RESOURCE_BIT;
        if (uacpi_namespace_for_each_child(handle, acpi_scan_child, NULL, types,
                                           UACPI_MAX_DEPTH_ANY, &rc) != UACPI_STATUS_OK) rc = -EIO;
    }
    mutex_unlock(&acpi_scan_lock);
    return rc;
}
