/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/capability.h>
#include <linux/dm-ioctl.h>
#include <linux/errno.h>
#include <linux/ioctl.h>
#include <reliefnt/block_map.h>
#include <reliefnt/heap.h>
#include <reliefnt/sched.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/user_namespace.h>

#define DM_LINEAR_TABLE_BYTES (8u * 1024u * 1024u)

struct mapper_device {
    struct mapper_device *next;
    uint64_t number, source, source_sequence;
    char name[DM_NAME_LEN], uuid[DM_UUID_LEN];
    struct block_extent *inactive;
    uint32_t count, event;
    bool active, deferred, readonly;
};

/* Block and user-memory operations run under kernel execution ownership. */
static struct mapper_device *devices;
static uint32_t next_minor;

static void prune_devices(void)
{
    struct mapper_device **at = &devices;
    while (*at) {
        struct mapper_device *device = *at;
        if (!device->active || block_map_open_count(device->number) >= 0) {
            at = &device->next;
            continue;
        }
        *at = device->next;
        kernel_free(device->inactive);
        kernel_free(device);
    }
}

static bool contains(const char *text, char byte, size_t length)
{
    for (size_t i = 0; i < length; ++i)
        if (text[i] == byte) return true;
    return false;
}

static bool decimal(const char **text, uint64_t max, uint64_t *out)
{
    const char *p = *text;
    if (*p < '0' || *p > '9') return false;
    uint64_t value = 0;
    do {
        unsigned digit = *p++ - '0';
        if (value > (max - digit) / 10u) return false;
        value = value * 10u + digit;
    } while (*p >= '0' && *p <= '9');
    *text = p;
    *out = value;
    return true;
}

static int load_linear(struct mapper_device *device, const struct dm_ioctl *io, const char *bytes)
{
    if (device->active || !(io->flags & DM_READONLY_FLAG)) return -EOPNOTSUPP;
    if (!io->target_count || io->target_count > BLOCK_MAP_MAX_EXTENTS ||
        io->data_start < sizeof(*io) || io->data_start > io->data_size ||
        io->data_start % 8u ||
        io->target_count > (io->data_size - io->data_start) / (sizeof(struct dm_target_spec) + 1u))
        return -EINVAL;

    struct block_extent *extents = kernel_malloc((size_t)io->target_count * sizeof(*extents));
    if (!extents) return -ENOMEM;
    uint64_t logical = 0, source = 0;
    size_t offset = io->data_start - sizeof(*io);
    size_t end = io->data_size - sizeof(*io);
    int rc = -EINVAL;
    for (uint32_t i = 0; i < io->target_count; ++i) {
        if (end - offset < sizeof(struct dm_target_spec)) goto out;
        const struct dm_target_spec *target = (const void *)(bytes + offset);
        size_t span = target->next ? target->next : end - offset;
        if (span <= sizeof(*target) || span > end - offset ||
            (target->next && target->next % 8u) ||
            (!target->next && i + 1u < io->target_count) ||
            !target->length || target->sector_start != logical ||
            target->length > UINT64_MAX - logical)
            goto out;
        if (__builtin_memcmp(target->target_type, "linear", sizeof("linear"))) {
            rc = -EOPNOTSUPP;
            goto out;
        }
        const char *params = (const char *)(target + 1);
        if (!contains(params, 0, span - sizeof(*target))) goto out;
        uint64_t major, minor, first;
        if (!decimal(&params, 4095, &major) || *params++ != ':' ||
            !decimal(&params, 1048575, &minor) || *params++ != ' ')
            goto out;
        while (*params == ' ') ++params;
        if (!decimal(&params, UINT64_MAX, &first)) goto out;
        while (*params == ' ') ++params;
        if (*params) goto out;
        uint64_t number = block_device_make_number(major, minor);
        if (!number) goto out;
        if (source && source != number) {
            rc = -EOPNOTSUPP;
            goto out;
        }
        source = number;
        extents[i] = (struct block_extent){first, target->length};
        logical += target->length;
        offset += span;
    }
    struct block_device_ref ref = {0};
    rc = block_device_get(source, &ref);
    if (rc) goto out;
    struct block_device_info info;
    rc = block_device_info(&ref, &info);
    if (!rc && (info.block_size != 512 || info.transport == BLOCK_TRANSPORT_MAPPER ||
                info.flags & BLOCK_DEVICE_OPTICAL))
        rc = -EOPNOTSUPP;
    for (uint32_t i = 0; !rc && i < io->target_count; ++i)
        if (extents[i].first >= info.blocks || extents[i].count > info.blocks - extents[i].first)
            rc = -EINVAL;
    if (!rc && logical > UINT64_MAX / 512u) rc = -EOVERFLOW;
    if (!rc) {
        kernel_free(device->inactive);
        device->inactive = extents;
        device->source = source;
        device->source_sequence = block_device_sequence(&ref);
        device->count = io->target_count;
        device->readonly = true;
        extents = NULL;
    }
    block_device_put(&ref);
out:
    kernel_free(extents);
    return rc;
}

static int activate(struct mapper_device *device)
{
    if (device->active) return 0;
    if (!device->inactive) return -EINVAL;
    struct block_device_ref source = {0};
    int rc = block_device_get(device->source, &source);
    if (rc) return rc;
    if (block_device_sequence(&source) != device->source_sequence)
        rc = -ENODEV;
    else
        rc = block_map_create(&source, device->inactive, device->count, device->number);
    block_device_put(&source);
    if (!rc) {
        device->active = true;
        ++device->event;
        kernel_free(device->inactive);
        device->inactive = NULL;
    }
    return rc;
}

static int prepare(struct task *task, uint64_t address, size_t size, bool output)
{
#ifdef CONFIG_SWAP
    int rc = swap_prepare_user_range(task, address, size, output);
    if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    if (rc < 0) return -EFAULT;
#else
    (void)task;
#endif
    return (output ? user_range_writable(address, size) : user_range_ok(address, size)) ? 0 : -EFAULT;
}

static struct mapper_device **find_device(const struct dm_ioctl *io)
{
    struct mapper_device **at = &devices;
    while (*at) {
        struct mapper_device *device = *at;
        if (io->uuid[0] ? !__builtin_strcmp(io->uuid, device->uuid) :
            io->name[0] ? !__builtin_strcmp(io->name, device->name) : io->dev == device->number)
            break;
        at = &device->next;
    }
    return at;
}

int64_t block_mapper_ioctl(uint32_t request, uint64_t address)
{
    switch (request) {
    case DM_VERSION:
    case DM_DEV_CREATE:
    case DM_TABLE_LOAD:
    case DM_TABLE_CLEAR:
    case DM_DEV_SUSPEND:
    case DM_DEV_STATUS:
    case DM_DEV_REMOVE:
        break;
    default:
        return -ENOTTY;
    }

    struct task *task = sched_current_task();
    if (!task || !(task_initial_capabilities(task) & (1ULL << CAP_SYS_ADMIN))) return -EACCES;
    struct dm_ioctl io;
    int rc = prepare(task, address, sizeof(io), false);
    if (rc) return rc;
    rc = prepare(task, address, sizeof(io), true);
    if (rc) return rc;
    __builtin_memcpy(&io, (const void *)(uintptr_t)address, sizeof(io));
    const uint32_t version[3] = {4, 27, 0};
    __builtin_memcpy((void *)(uintptr_t)address, version, sizeof(version));
    if (io.version[0] != version[0] || io.version[1] > version[1]) return -EINVAL;
    if (request == DM_VERSION) return 0;
    if (io.data_size < sizeof(io) || io.data_size > DM_LINEAR_TABLE_BYTES ||
        !contains(io.name, 0, sizeof(io.name)) || !contains(io.uuid, 0, sizeof(io.uuid)))
        return -EINVAL;

    char *table = NULL;
    if (request == DM_TABLE_LOAD) {
        size_t length = io.data_size - sizeof(io);
        if (!length) return -EINVAL;
        rc = prepare(task, address + sizeof(io), length, false);
        if (rc) return rc;
        table = kernel_malloc(length);
        if (!table) return -ENOMEM;
        __builtin_memcpy(table, (const void *)(uintptr_t)(address + sizeof(io)), length);
    }
    prune_devices();
    struct mapper_device **at = find_device(&io);
    struct mapper_device *device = *at;
    if (request == DM_DEV_CREATE) {
        if (!io.name[0] || contains(io.name, '/', __builtin_strlen(io.name)) ||
            !__builtin_strcmp(io.name, ".") || !__builtin_strcmp(io.name, "..") ||
            (io.flags & DM_PERSISTENT_DEV_FLAG)) { rc = -EINVAL; goto out; }
        for (struct mapper_device *existing = devices; existing; existing = existing->next)
            if (!__builtin_strcmp(io.name, existing->name) ||
                (io.uuid[0] && !__builtin_strcmp(io.uuid, existing->uuid))) { rc = -EBUSY; goto out; }
        if (next_minor >= 1048576) { rc = -ENOSPC; goto out; }
        device = kernel_malloc(sizeof(*device));
        if (!device) { rc = -ENOMEM; goto out; }
        *device = (struct mapper_device){.next = devices,
            .number = block_device_make_number(BLOCK_MAP_MAJOR, next_minor++)};
        __builtin_memcpy(device->name, io.name, sizeof(io.name));
        __builtin_memcpy(device->uuid, io.uuid, sizeof(io.uuid));
        devices = device;
    } else {
        if (!device) { rc = -ENXIO; goto out; }
        switch (request) {
        case DM_TABLE_LOAD:
            rc = load_linear(device, &io, table);
            break;
        case DM_TABLE_CLEAR:
            kernel_free(device->inactive);
            device->inactive = NULL;
            if (!device->active) device->count = 0;
            break;
        case DM_DEV_SUSPEND:
            rc = (io.flags & DM_SUSPEND_FLAG) ? -EOPNOTSUPP : activate(device);
            break;
        case DM_DEV_REMOVE:
            if (device->active) rc = block_map_remove(device->number, io.flags & DM_DEFERRED_REMOVE);
            if (rc) break;
            if (device->active && block_map_open_count(device->number) >= 0) {
                device->deferred = true;
            } else {
                *at = device->next;
                kernel_free(device->inactive);
                kernel_free(device);
                device = NULL;
            }
            break;
        default:
            break;
        }
        if (rc) goto out;
    }
    __builtin_memcpy(io.version, version, sizeof(version));
    io.data_size = sizeof(io);
    io.flags = 0;
    io.open_count = 0;
    if (device) {
        io.dev = device->number;
        io.event_nr = device->event;
        io.target_count = device->active ? device->count : 0;
        io.flags = (device->active ? DM_ACTIVE_PRESENT_FLAG : DM_SUSPEND_FLAG) |
                   (device->inactive ? DM_INACTIVE_PRESENT_FLAG : 0) |
                   (device->readonly ? DM_READONLY_FLAG : 0) |
                   (device->deferred ? DM_DEFERRED_REMOVE : 0);
        if (device->active) io.open_count = block_map_open_count(device->number);
        __builtin_memcpy(io.name, device->name, sizeof(io.name));
        __builtin_memcpy(io.uuid, device->uuid, sizeof(io.uuid));
    }
    __builtin_memcpy((void *)(uintptr_t)address, &io, sizeof(io));
out:
    kernel_free(table);
    return rc;
}
