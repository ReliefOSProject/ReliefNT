/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/kstrtox.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <acpi/uacpi.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include "internal.h"

/** @copydoc acpi_dev_uid_to_integer */
int acpi_dev_uid_to_integer(struct acpi_device *adev, u64 *integer)
{
    if (!adev) return -ENODEV;
    const char *uid = acpi_device_uid(adev);
    return uid ? kstrtou64(uid, 0, integer) : -ENODATA;
}
EXPORT_SYMBOL_GPL(acpi_dev_uid_to_integer);

acpi_status acpi_result(uacpi_status status)
{
    switch (status) {
    case UACPI_STATUS_OK: return AE_OK;
    case UACPI_STATUS_OUT_OF_MEMORY: return AE_NO_MEMORY;
    case UACPI_STATUS_NOT_FOUND: return AE_NOT_FOUND;
    case UACPI_STATUS_INVALID_ARGUMENT: return AE_BAD_PARAMETER;
    case UACPI_STATUS_ALREADY_EXISTS: return AE_ALREADY_EXISTS;
    case UACPI_STATUS_TYPE_MISMATCH: return AE_TYPE;
    case UACPI_STATUS_TIMEOUT: return AE_TIME;
    default: return AE_ERROR;
    }
}

uacpi_namespace_node *acpi_node(acpi_handle handle)
{
    return !handle || handle == ACPI_ROOT_OBJECT ? uacpi_namespace_root() : handle;
}

acpi_status acpi_get_handle(acpi_handle parent, acpi_string path, acpi_handle *out)
{
    if (!out || !path || (!parent && *path != '\\')) return AE_BAD_PARAMETER;
    uacpi_namespace_node *node;
    uacpi_status rc = uacpi_namespace_node_find(acpi_node(parent), path, &node);
    if (!rc) *out = node;
    return acpi_result(rc);
}
EXPORT_SYMBOL(acpi_get_handle);

acpi_status acpi_get_parent(acpi_handle obj, acpi_handle *parent)
{
    if (!obj || !parent) return AE_BAD_PARAMETER;
    *parent = uacpi_namespace_node_parent(acpi_node(obj));
    return *parent ? AE_OK : AE_NOT_FOUND;
}
EXPORT_SYMBOL(acpi_get_parent);

bool acpi_has_method(acpi_handle obj, char *name)
{
    acpi_handle method;
    return acpi_get_handle(obj, name, &method) == AE_OK;
}
EXPORT_SYMBOL(acpi_has_method);

static void free_args(uacpi_object_array *args)
{
    while (args->count) uacpi_object_unref(args->objects[--args->count]);
    kfree(args->objects);
}

static acpi_status convert_args(const union acpi_object *src, u32 count,
                                uacpi_object_array *out, unsigned int depth)
{
    if (depth > 64) return AE_LIMIT;
    if (!count) return AE_OK;
    if (!src) return AE_BAD_PARAMETER;
    out->objects = kmalloc_array(count, sizeof(*out->objects), GFP_KERNEL);
    if (!out->objects) return AE_NO_MEMORY;
    acpi_status status = AE_OK;
    for (u32 i = 0; i < count; ++i) {
        const union acpi_object *obj = &src[i];
        uacpi_object *arg = NULL;
        switch (obj->type) {
        case ACPI_TYPE_INTEGER:
            arg = uacpi_object_create_integer(obj->integer.value);
            break;
        case ACPI_TYPE_STRING:
            if (!obj->string.pointer) { status = AE_BAD_PARAMETER; break; }
            arg = uacpi_object_create_string((uacpi_data_view){
                .text = obj->string.pointer, .length = obj->string.length,
            });
            break;
        case ACPI_TYPE_BUFFER:
            if (!obj->buffer.pointer && obj->buffer.length) { status = AE_BAD_PARAMETER; break; }
            arg = uacpi_object_create_buffer((uacpi_data_view){
                .bytes = obj->buffer.pointer, .length = obj->buffer.length,
            });
            break;
        case ACPI_TYPE_PACKAGE: {
            uacpi_object_array sub = {0};
            status = convert_args(obj->package.elements, obj->package.count, &sub, depth + 1);
            if (!status) {
                arg = uacpi_object_create_package(sub);
                free_args(&sub);
            }
            break;
        }
        default:
            status = AE_TYPE;
            break;
        }
        if (!arg) {
            free_args(out);
            return status ? status : AE_NO_MEMORY;
        }
        out->objects[out->count++] = arg;
    }
    return AE_OK;
}

/* Compute and fill the ACPICA flat representation with the same traversal.
 * All array and payload pointers refer to the caller's one returned buffer. */
struct acpi_output {
    u8 *base;
    size_t used;
};

static acpi_status reserve_bytes(struct acpi_output *out, size_t bytes, void **ptr)
{
    if (bytes > SIZE_MAX - 7) return AE_LIMIT;
    bytes = (bytes + 7) & ~(size_t)7;
    if (bytes > SIZE_MAX - out->used) return AE_LIMIT;
    *ptr = out->base ? out->base + out->used : NULL;
    out->used += bytes;
    return AE_OK;
}

static acpi_status export_object(uacpi_object *src, union acpi_object *dst,
                                 struct acpi_output *out, unsigned int depth)
{
    if (depth > 64) return AE_LIMIT;
    if (!src) return AE_OK;
    void *storage;
    uacpi_data_view view;
    uacpi_u64 number;
    acpi_status status;
    switch (uacpi_object_get_type(src)) {
    case UACPI_OBJECT_UNINITIALIZED:
        return AE_OK;
    case UACPI_OBJECT_INTEGER:
        if (uacpi_object_get_integer(src, &number)) return AE_TYPE;
        if (dst) {
            dst->type = ACPI_TYPE_INTEGER;
            dst->integer.value = number;
        }
        return AE_OK;
    case UACPI_OBJECT_STRING:
    case UACPI_OBJECT_BUFFER: {
        bool string = uacpi_object_get_type(src) == UACPI_OBJECT_STRING;
        if (uacpi_object_get_string_or_buffer(src, &view)) return AE_TYPE;
        size_t len = view.length;
        if (string && len && !view.const_bytes[len - 1]) --len;
        if (len > UINT32_MAX) return AE_LIMIT;
        status = reserve_bytes(out, len + string, &storage);
        if (status || !dst) return status;
        if (len) memcpy(storage, view.const_bytes, len);
        if (string) {
            dst->type = ACPI_TYPE_STRING;
            dst->string.length = len;
            dst->string.pointer = storage;
            dst->string.pointer[len] = 0;
        } else {
            dst->type = ACPI_TYPE_BUFFER;
            dst->buffer.length = len;
            dst->buffer.pointer = storage;
        }
        return AE_OK;
    }
    case UACPI_OBJECT_PACKAGE: {
        uacpi_object_array array;
        if (uacpi_object_get_package(src, &array)) return AE_TYPE;
        if (array.count > UINT32_MAX || array.count > SIZE_MAX / sizeof(*dst)) return AE_LIMIT;
        status = reserve_bytes(out, array.count * sizeof(*dst), &storage);
        if (status) return status;
        if (dst) {
            dst->type = ACPI_TYPE_PACKAGE;
            dst->package.count = array.count;
            dst->package.elements = storage;
        }
        for (size_t i = 0; i < array.count; ++i) {
            status = export_object(array.objects[i], dst ? dst->package.elements + i : NULL,
                                   out, depth + 1);
            if (status) return status;
        }
        return AE_OK;
    }
    case UACPI_OBJECT_REFERENCE: {
        uacpi_object *value;
        if (uacpi_object_get_dereferenced(src, &value)) return AE_TYPE;
        status = export_object(value, dst, out, depth + 1);
        uacpi_object_unref(value);
        return status;
    }
    default: return AE_TYPE;
    }
}

static acpi_status export_result(uacpi_object *obj, struct acpi_buffer *result)
{
    if (!obj) {
        result->length = 0;
        return AE_OK;
    }
    struct acpi_output out = { .used = sizeof(union acpi_object) };
    acpi_status status = export_object(obj, NULL, &out, 0);
    if (status) return status;
    size_t capacity = result->length;
    result->length = out.used;
    bool alloc = capacity == ACPI_ALLOCATE_BUFFER || capacity == ACPI_ALLOCATE_LOCAL_BUFFER;
    if (alloc) {
        result->pointer = kzalloc(out.used, GFP_KERNEL);
        if (!result->pointer) return AE_NO_MEMORY;
    } else {
        if (capacity < out.used) return AE_BUFFER_OVERFLOW;
        if (!result->pointer) return AE_BAD_PARAMETER;
        memset(result->pointer, 0, out.used);
    }
    out.base = result->pointer;
    out.used = sizeof(union acpi_object);
    status = export_object(obj, result->pointer, &out, 0);
    if (status && alloc) {
        kfree(result->pointer);
        result->pointer = NULL;
    }
    return status;
}

/** @brief Evaluate an AML method and return a caller-owned ACPICA object buffer. */
acpi_status acpi_evaluate_object(acpi_handle handle, acpi_string path, struct acpi_object_list *args,
                                 struct acpi_buffer *result)
{
    if (!handle && (!path || *path != '\\')) return AE_BAD_PARAMETER;
    uacpi_object_array params = {0};
    if (args) {
        if (args->count > 7) return AE_LIMIT;
        acpi_status rc = convert_args(args->pointer, args->count, &params, 0);
        if (rc) return rc;
    }
    uacpi_object *obj = NULL;
    uacpi_status rc = uacpi_eval(acpi_node(handle), path, params.count ? &params : NULL,
                                 result ? &obj : NULL);
    free_args(&params);
    acpi_status status = acpi_result(rc);
    if (result && !status) status = export_result(obj, result);
    if (obj) uacpi_object_unref(obj);
    return status;
}
EXPORT_SYMBOL(acpi_evaluate_object);

acpi_status acpi_evaluate_object_typed(acpi_handle handle, acpi_string path, struct acpi_object_list *args,
                                       struct acpi_buffer *result, acpi_object_type type)
{
    if (!result) return AE_BAD_PARAMETER;
    bool allocated = result->length == ACPI_ALLOCATE_BUFFER || result->length == ACPI_ALLOCATE_LOCAL_BUFFER;
    acpi_status status = acpi_evaluate_object(handle, path, args, result);
    if (status || type == ACPI_TYPE_ANY) return status;
    if (!result->length) return AE_NULL_OBJECT;
    union acpi_object *obj = result->pointer;
    if (obj->type == type) return AE_OK;
    if (allocated) {
        kfree(result->pointer);
        result->pointer = NULL;
    }
    result->length = 0;
    return AE_TYPE;
}
EXPORT_SYMBOL(acpi_evaluate_object_typed);

acpi_status acpi_evaluate_integer(acpi_handle handle, acpi_string path, struct acpi_object_list *args,
                                  unsigned long long *value)
{
    if (!value) return AE_BAD_PARAMETER;
    union acpi_object obj;
    struct acpi_buffer buf = { sizeof(obj), &obj };
    acpi_status status = acpi_evaluate_object_typed(handle, path, args, &buf, ACPI_TYPE_INTEGER);
    if (!status) *value = obj.integer.value;
    return status;
}
EXPORT_SYMBOL(acpi_evaluate_integer);

acpi_status acpi_execute_simple_method(acpi_handle handle, char *name, u64 value)
{
    union acpi_object arg = { .integer = { ACPI_TYPE_INTEGER, value } };
    struct acpi_object_list args = { 1, &arg };
    return acpi_evaluate_object(handle, name, &args, NULL);
}
EXPORT_SYMBOL(acpi_execute_simple_method);

struct acpi_notify_registration {
    struct list_head node;
    acpi_handle handle;
    acpi_notify_handler handler;
    void *context;
    u32 type;
};
static LIST_HEAD(notify_handlers);
static DEFINE_MUTEX(notify_mutex);

static uacpi_status acpi_dispatch_notify(uacpi_handle ctx, uacpi_namespace_node *node, uacpi_u64 event)
{
    struct acpi_notify_registration *reg = ctx;
    if (reg->type & (event < 0x80 ? ACPI_SYSTEM_NOTIFY : ACPI_DEVICE_NOTIFY))
        reg->handler(node, event, reg->context);
    return UACPI_STATUS_OK;
}

acpi_status acpi_install_notify_handler(acpi_handle obj, u32 type, acpi_notify_handler handler, void *ctx)
{
    if (!obj || !handler || !type || type > ACPI_ALL_NOTIFY) return AE_BAD_PARAMETER;
    struct acpi_notify_registration *reg = kmalloc(sizeof(*reg), GFP_KERNEL);
    if (!reg) return AE_NO_MEMORY;
    reg->handle = obj;
    reg->type = type;
    reg->handler = handler;
    reg->context = ctx;
    mutex_lock(&notify_mutex);
    uacpi_status rc = uacpi_install_notify_handler(acpi_node(obj), acpi_dispatch_notify, reg);
    if (!rc) list_add_tail(&reg->node, &notify_handlers);
    mutex_unlock(&notify_mutex);
    if (rc) kfree(reg);
    return acpi_result(rc);
}
EXPORT_SYMBOL(acpi_install_notify_handler);

acpi_status acpi_remove_notify_handler(acpi_handle obj, u32 type, acpi_notify_handler handler)
{
    if (!obj || !handler || !type || type > ACPI_ALL_NOTIFY) return AE_BAD_PARAMETER;
    struct acpi_notify_registration *reg;
    mutex_lock(&notify_mutex);
    list_for_each_entry(reg, &notify_handlers, node) {
        if (reg->handle != obj || reg->type != type || reg->handler != handler) continue;
        list_del(&reg->node);
        mutex_unlock(&notify_mutex);
        uacpi_status rc = uacpi_uninstall_notify_handler(acpi_node(obj), acpi_dispatch_notify);
        if (!rc) kfree(reg);
        else {
            mutex_lock(&notify_mutex);
            list_add_tail(&reg->node, &notify_handlers);
            mutex_unlock(&notify_mutex);
        }
        return acpi_result(rc);
    }
    mutex_unlock(&notify_mutex);
    return AE_NOT_EXIST;
}
EXPORT_SYMBOL(acpi_remove_notify_handler);

int acpi_dev_install_notify_handler(struct acpi_device *adev, u32 type,
                                    acpi_notify_handler handler, void *ctx)
{
    acpi_status rc = acpi_install_notify_handler(adev->handle, type, handler, ctx);
    return rc == AE_NO_MEMORY ? -ENOMEM : rc == AE_OK ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(acpi_dev_install_notify_handler);
void acpi_dev_remove_notify_handler(struct acpi_device *adev, u32 type, acpi_notify_handler handler)
{
    acpi_remove_notify_handler(adev->handle, type, handler);
}
EXPORT_SYMBOL_GPL(acpi_dev_remove_notify_handler);

union acpi_object *acpi_evaluate_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 func,
                                      union acpi_object *argv4)
{
    if (!guid || !handle)
        return NULL;
    union acpi_object params[] = {
        { .buffer = { ACPI_TYPE_BUFFER, sizeof(guid->b), (u8 *)guid->b } },
        { .integer = { ACPI_TYPE_INTEGER, rev } },
        { .integer = { ACPI_TYPE_INTEGER, func } },
        { .package = { ACPI_TYPE_PACKAGE, 0, NULL } },
    };
    struct acpi_object_list args = { ARRAY_SIZE(params), params };
    struct acpi_buffer result = { ACPI_ALLOCATE_BUFFER, NULL };
    if (argv4)
        params[3] = *argv4;
    if (ACPI_FAILURE(acpi_evaluate_object(handle, "_DSM", &args, &result)))
        return NULL;
    return result.pointer;
}
EXPORT_SYMBOL(acpi_evaluate_dsm);

union acpi_object *acpi_evaluate_dsm_typed(acpi_handle handle, const guid_t *guid, u64 rev,
                                            u64 func, union acpi_object *argv4, acpi_object_type type)
{
    union acpi_object *value = acpi_evaluate_dsm(handle, guid, rev, func, argv4);
    if (value && value->type != type) {
        ACPI_FREE(value);
        return NULL;
    }
    return value;
}
EXPORT_SYMBOL(acpi_evaluate_dsm_typed);

bool acpi_check_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 funcs)
{
    if (!funcs)
        return false;
    union acpi_object *obj = acpi_evaluate_dsm(handle, guid, rev, 0, NULL);
    if (!obj)
        return false;
    u64 mask = 0;
    if (obj->type == ACPI_TYPE_INTEGER)
        mask = obj->integer.value;
    else if (obj->type == ACPI_TYPE_BUFFER)
        for (unsigned int i = 0; i < obj->buffer.length && i < sizeof(mask); i++)
            mask |= (u64)obj->buffer.pointer[i] << (8 * i);
    ACPI_FREE(obj);
    return (mask & 1) && (mask & funcs) == funcs;
}
EXPORT_SYMBOL(acpi_check_dsm);

struct acpi_attached_data {
    struct list_head list;
    acpi_handle handle;
    acpi_object_handler handler;
    void *data;
};
static LIST_HEAD(attached_data);
static DEFINE_MUTEX(attached_data_lock);

static struct acpi_attached_data *acpi_find_data(acpi_handle handle, acpi_object_handler handler)
{
    struct acpi_attached_data *entry;
    list_for_each_entry(entry, &attached_data, list)
        if (entry->handle == handle && entry->handler == handler) return entry;
    return NULL;
}

acpi_status acpi_attach_data(acpi_handle handle, acpi_object_handler handler, void *data)
{
    if (!handle || !handler || !data) return AE_BAD_PARAMETER;
    struct acpi_attached_data *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) return AE_NO_MEMORY;
    entry->handle = handle;
    entry->handler = handler;
    entry->data = data;
    mutex_lock(&attached_data_lock);
    if (acpi_find_data(handle, handler)) {
        mutex_unlock(&attached_data_lock);
        kfree(entry);
        return AE_ALREADY_EXISTS;
    }
    list_add_tail(&entry->list, &attached_data);
    mutex_unlock(&attached_data_lock);
    return AE_OK;
}
EXPORT_SYMBOL(acpi_attach_data);

acpi_status acpi_get_data(acpi_handle handle, acpi_object_handler handler, void **data)
{
    if (!handle || !handler || !data) return AE_BAD_PARAMETER;
    mutex_lock(&attached_data_lock);
    struct acpi_attached_data *entry = acpi_find_data(handle, handler);
    if (entry) *data = entry->data;
    mutex_unlock(&attached_data_lock);
    return entry ? AE_OK : AE_NOT_FOUND;
}
EXPORT_SYMBOL(acpi_get_data);

acpi_status acpi_detach_data(acpi_handle handle, acpi_object_handler handler)
{
    if (!handle || !handler) return AE_BAD_PARAMETER;
    mutex_lock(&attached_data_lock);
    struct acpi_attached_data *entry = acpi_find_data(handle, handler);
    if (entry) list_del(&entry->list);
    mutex_unlock(&attached_data_lock);
    if (!entry) return AE_NOT_FOUND;
    kfree(entry);
    return AE_OK;
}
EXPORT_SYMBOL(acpi_detach_data);
