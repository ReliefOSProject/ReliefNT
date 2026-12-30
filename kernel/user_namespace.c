/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/proc_ns.h>
#include <linux/user_namespace.h>
#include <linux/highuid.h>
#include <linux/sysctl.h>
#include <linux/init.h>

int overflowuid = DEFAULT_OVERFLOWUID;
int overflowgid = DEFAULT_OVERFLOWGID;
#include <reliefnt/heap.h>
#include <reliefnt/text_stream.h>
#include <linux/errno.h>

#include <linux/export.h>
#include <linux/slab.h>
#include <linux/string.h>

#define INITIAL_ID_MAP { .extent = {{ 0, 0, UINT32_MAX }}, .nr_extents = 1 }
struct user_namespace init_user_ns = {
    .ns = { .count = REFCOUNT_INIT(3), .inum = PROC_USER_INIT_INO, .ops = &userns_operations },
    .uid_map = INITIAL_ID_MAP, .gid_map = INITIAL_ID_MAP, .projid_map = INITIAL_ID_MAP,
    .owner = GLOBAL_ROOT_UID, .group = GLOBAL_ROOT_GID,
};
EXPORT_SYMBOL_GPL(init_user_ns);

/* Validate all ranges and parent translations before publishing nr_extents. */
struct id_map_input {
    u32 count;
    struct uid_gid_extent extents[];
};

static const struct uid_gid_map *namespace_map(const struct user_namespace *ns, bool group)
{
    const struct uid_gid_map *map = group ? &ns->gid_map : &ns->uid_map;
    return __atomic_load_n(&map->nr_extents, __ATOMIC_ACQUIRE) ? map : NULL;
}

static u32 extent_key(const struct uid_gid_extent *entry, bool reverse)
{
    return reverse ? entry->lower_first : entry->first;
}

static void sort_extents(struct uid_gid_extent *entries, u32 nr, bool reverse)
{
    for (u32 i = 1; i < nr; ++i) {
        struct uid_gid_extent saved = entries[i];
        u32 pos = i;
        while (pos && extent_key(&entries[pos - 1], reverse) > extent_key(&saved, reverse)) {
            entries[pos] = entries[pos - 1];
            --pos;
        }
        entries[pos] = saved;
    }
}

static int publish_map(struct uid_gid_map *dst, const struct id_map_input *src)
{
    u32 nr = src->count;
    size_t size = nr * sizeof(src->extents[0]);
    if (nr <= UID_GID_MAP_MAX_BASE_EXTENTS) {
        memcpy(dst->extent, src->extents, size);
    } else {
        struct uid_gid_extent *forward = kmemdup(src->extents, size, GFP_KERNEL);
        struct uid_gid_extent *reverse = kmemdup(src->extents, size, GFP_KERNEL);
        if (!forward || !reverse) {
            kfree(forward);
            kfree(reverse);
            return -ENOMEM;
        }
        sort_extents(forward, nr, false);
        sort_extents(reverse, nr, true);
        dst->forward = forward;
        dst->reverse = reverse;
    }
    __atomic_store_n(&dst->nr_extents, nr, __ATOMIC_RELEASE);
    return 0;
}

static void free_map(struct uid_gid_map *map)
{
    if (map->nr_extents <= UID_GID_MAP_MAX_BASE_EXTENTS) return;
    kfree(map->forward);
    kfree(map->reverse);
}

static u32 map_range(const struct uid_gid_map *map, u32 id, u32 count, bool reverse)
{
    if (!count || (u64)id + count > UINT32_MAX) return UINT32_MAX;
    u32 nr = __atomic_load_n(&map->nr_extents, __ATOMIC_ACQUIRE);
    const struct uid_gid_extent *entries = map->extent;
    u32 start = 0;
    if (nr > UID_GID_MAP_MAX_BASE_EXTENTS) {
        entries = reverse ? map->reverse : map->forward;
        /* Find the last extent starting no later than id. */
        while (nr - start > 1) {
            u32 mid = start + (nr - start) / 2;
            if (extent_key(&entries[mid], reverse) <= id) start = mid;
            else nr = mid;
        }
    }
    for (u32 i = start; i < nr; ++i) {
        const struct uid_gid_extent *entry = &entries[i];
        u32 base = extent_key(entry, reverse);
        if (id >= base && (u64)(id - base) + count <= entry->count)
            return extent_key(entry, !reverse) + (id - base);
    }
    return UINT32_MAX;
}

u32 map_id_down(struct uid_gid_map *map, u32 id)
{
    return map_range(map, id, 1, false);
}
EXPORT_SYMBOL(map_id_down);

u32 map_id_up(struct uid_gid_map *map, u32 id)
{
    return map_range(map, id, 1, true);
}
EXPORT_SYMBOL(map_id_up);

static u32 namespace_range_to_kernel(const struct user_namespace *ns, bool group, u32 id, u32 count)
{
    if (!ns) ns = &init_user_ns;
    return map_range(group ? &ns->gid_map : &ns->uid_map, id, count, false);
}

uint32_t user_namespace_id_to_kernel(const struct user_namespace *ns, bool group, uint32_t id)
{
    return namespace_range_to_kernel(ns, group, id, 1);
}

uint32_t user_namespace_id_from_kernel(const struct user_namespace *ns, bool group, uint32_t id)
{
    if (!ns) ns = &init_user_ns;
    return map_range(group ? &ns->gid_map : &ns->uid_map, id, 1, true);
}

/** @copydoc user_namespace_id_from_kernel_munged */
uint32_t user_namespace_id_from_kernel_munged(const struct user_namespace *ns, bool group,
                                            uint32_t id)
{
    uint32_t local = user_namespace_id_from_kernel(ns, group, id);
    return local == UINT32_MAX ? (uint32_t)(group ? overflowgid : overflowuid) : local;
}

/** @copydoc user_namespace_may_setgroups */
bool user_namespace_may_setgroups(const struct user_namespace *ns)
{
    return !ns || (namespace_map(ns, true) &&
                   !__atomic_load_n(&ns->setgroups_denied, __ATOMIC_ACQUIRE));
}

/** @copydoc get_user_ns */
struct user_namespace *get_user_ns(struct user_namespace *ns)
{
    if (ns) refcount_inc(&ns->ns.count);
    return ns;
}

/** @copydoc put_user_ns */
void put_user_ns(struct user_namespace *ns)
{
    while (ns && refcount_dec_and_test(&ns->ns.count)) {
        struct user_namespace *parent = ns->parent;
        ns_free_inum(&ns->ns);
        free_map(&ns->uid_map);
        free_map(&ns->gid_map);
        free_map(&ns->projid_map);
        kernel_free(ns);
        ns = parent;
    }
}

/** @copydoc user_namespace_create */
int user_namespace_create(const struct task_struct *creator, struct user_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    if (!creator) return -LINUX_EINVAL;
    uint32_t level = creator->user_ns ? creator->user_ns->level + 1 : 1;
    if (level > 32) return -LINUX_ENOSPC;
    struct user_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return -LINUX_ENOMEM;
    *ns = (struct user_namespace){.ns = { .count = REFCOUNT_INIT(1), .ops = &userns_operations },
        .parent = get_user_ns(creator->user_ns),
        .owner = KUIDT_INIT(creator->euid), .group = KGIDT_INIT(creator->egid), .level = level,
        .setgroups_denied = creator->user_ns &&
            __atomic_load_n(&creator->user_ns->setgroups_denied, __ATOMIC_ACQUIRE),
        .parent_could_setfcap = task_ns_capable(creator, creator->user_ns, CAP_SETFCAP)};
    int rc = ns_alloc_inum(&ns->ns);
    if (rc) { put_user_ns(ns); return rc; }
    *out = ns;
    return 0;
}

/** @copydoc user_namespace_file_open */
int user_namespace_file_open(struct user_namespace *target, const struct task_struct *opener,
                            enum user_namespace_file_kind kind, bool write,
                            struct user_namespace_file *out)
{
    if (!out) return -LINUX_EINVAL;
    *out = (struct user_namespace_file){0};
    if (!opener || kind < USER_NAMESPACE_UID_MAP || kind > USER_NAMESPACE_SETGROUPS)
        return -LINUX_EINVAL;
    if (write && kind == USER_NAMESPACE_SETGROUPS && !task_ns_capable(opener, target, CAP_SYS_ADMIN))
        return -LINUX_EACCES;
    *out = (struct user_namespace_file){.target = get_user_ns(target),
        .opener_ns = get_user_ns(opener->user_ns), .euid = opener->euid,
        .egid = opener->egid, .capabilities = opener->cap_effective, .kind = kind};
    return 0;
}

/** @brief Emit the Linux ten-column decimal field without allocation.
 * @param stream Borrowed byte-slice emitter. @param value Unsigned ID or count.
 * @return None. Caller serializes map observation under execution ownership.
 */
static void namespace_emit_id(struct text_stream *stream, uint32_t value)
{
    unsigned width = 1;
    for (uint32_t n = value; n >= 10; n /= 10) ++width;
    for (; width < 10; ++width) text_string(stream, " ");
    text_unsigned(stream, value);
}

/** @copydoc user_namespace_file_read */
int user_namespace_file_read(const struct user_namespace_file *file, uint64_t offset,
                            void *buffer, uint32_t capacity, uint32_t *read)
{
    if (!read) return -LINUX_EINVAL;
    *read = 0;
    if (!file || (!buffer && capacity)) return -LINUX_EINVAL;
    struct text_stream stream = {.offset = offset, .buffer = buffer, .capacity = capacity};
    if (file->kind == USER_NAMESPACE_SETGROUPS) {
        bool denied = file->target && __atomic_load_n(&file->target->setgroups_denied, __ATOMIC_ACQUIRE);
        text_string(&stream, denied ? "deny\n" : "allow\n");
    } else {
        bool group = file->kind == USER_NAMESPACE_GID_MAP;
        const struct uid_gid_map *map = file->target ? namespace_map(file->target, group) : NULL;
        const struct user_namespace *viewer = file->opener_ns;
        if (viewer == file->target && viewer) viewer = viewer->parent;
        uint32_t count = file->target ? (map ? map->nr_extents : 0) : 1;
        for (uint32_t i = 0; i < count; ++i) {
            struct uid_gid_extent extent = map ? (count > UID_GID_MAP_MAX_BASE_EXTENTS ? map->forward : map->extent)[i] :
                (struct uid_gid_extent){0, 0, UINT32_MAX};
            namespace_emit_id(&stream, extent.first);
            text_string(&stream, " ");
            namespace_emit_id(&stream, user_namespace_id_from_kernel(viewer, group, extent.lower_first));
            text_string(&stream, " ");
            namespace_emit_id(&stream, extent.count);
            text_string(&stream, "\n");
        }
    }
    *read = stream.written;
    return 0;
}

/** @brief Recognize ASCII whitespace in one map row or policy value.
 * @param c Input byte. @return True for the six standard whitespace bytes.
 */
static bool namespace_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/** @brief Parse one unsigned decimal field inside a single bounded row.
 * @param cursor In/out borrowed position. @param end Exclusive row end.
 * @param out Required value output. @return Zero or -EINVAL on syntax/overflow.
 */
static int namespace_parse_id(const unsigned char **cursor, const unsigned char *end, uint32_t *out)
{
    const unsigned char *p = *cursor;
    while (p < end && namespace_space(*p)) ++p;
    if (p == end || *p < '0' || *p > '9') return -LINUX_EINVAL;
    uint32_t value = 0;
    do {
        uint32_t digit = *p++ - '0';
        if (value > (UINT32_MAX - digit) / 10) return -LINUX_EINVAL;
        value = value * 10 + digit;
    } while (p < end && *p >= '0' && *p <= '9');
    *out = value;
    *cursor = p;
    return 0;
}

/** @brief Parse independent local and parent ranges without publishing a map.
 * @param bytes Borrowed validated bytes, possibly NUL terminated within length.
 * @param length Exact write size. @param out Required owned candidate output.
 * @return Zero, -EINVAL or -ENOMEM. Failed candidates are freed. No user access.
 */
static int namespace_parse_map(const void *bytes, uint32_t length, struct id_map_input **out)
{
    *out = NULL;
    if (!length || length >= 4096) return -LINUX_EINVAL;
    uint32_t capacity = length / 6 + 1;
    if (capacity > UID_GID_MAP_MAX_EXTENTS) capacity = UID_GID_MAP_MAX_EXTENTS;
    struct id_map_input *map = kernel_malloc(sizeof(*map) + capacity * sizeof(map->extents[0]));
    if (!map) return -LINUX_ENOMEM;
    map->count = 0;
    const unsigned char *p = bytes, *end = p + length;
    for (const unsigned char *q = p; q < end; ++q) {
        if (!*q) { end = q; break; }
    }
    int rc = -LINUX_EINVAL;
    while (p < end) {
        if (map->count == capacity) goto fail;
        const unsigned char *line_end = p;
        while (line_end < end && *line_end != '\n') ++line_end;
        struct uid_gid_extent extent;
        if (namespace_parse_id(&p, line_end, &extent.first) || p == line_end || !namespace_space(*p) ||
            namespace_parse_id(&p, line_end, &extent.lower_first) || p == line_end || !namespace_space(*p) ||
            namespace_parse_id(&p, line_end, &extent.count)) goto fail;
        while (p < line_end && namespace_space(*p)) ++p;
        if (p != line_end || !extent.count || (uint64_t)extent.first + extent.count > UINT32_MAX ||
            (uint64_t)extent.lower_first + extent.count > UINT32_MAX) goto fail;
        for (uint32_t i = 0; i < map->count; ++i) {
            const struct uid_gid_extent *other = &map->extents[i];
            if (((uint64_t)extent.first < (uint64_t)other->first + other->count &&
                 (uint64_t)other->first < (uint64_t)extent.first + extent.count) ||
                ((uint64_t)extent.lower_first < (uint64_t)other->lower_first + other->count &&
                 (uint64_t)other->lower_first < (uint64_t)extent.lower_first + extent.count)) goto fail;
        }
        map->extents[map->count++] = extent;
        p = line_end < end ? line_end + 1 : end;
    }
    if (!map->count) goto fail;
    *out = map;
    return 0;
fail:
    kernel_free(map);
    return rc;
}

/** @brief Check captured opener authority over a retained namespace.
 * @param file Borrowed successful capture. @param ns Borrowed target scope.
 * @param capability Linux capability number. @return Scoped authorization.
 */
static bool namespace_file_capable(const struct user_namespace_file *file,
                                    const struct user_namespace *ns, unsigned capability)
{
    return user_namespace_capable(file->opener_ns, file->euid, file->capabilities, ns, capability);
}

/** @brief Authorize unconverted parent ranges against current and open credentials.
 * @param file Borrowed capture. @param writer Execution-owned current task.
 * @param map Parsed candidate with parent-local lower IDs.
 * @return True for a safe map, false without changing any namespace state.
 */
static bool namespace_map_permitted(const struct user_namespace_file *file, const struct task_struct *writer,
                                     const struct id_map_input *map)
{
    const struct user_namespace *ns = file->target;
    bool group = file->kind == USER_NAMESPACE_GID_MAP;
    if (!group) {
        for (uint32_t i = 0; i < map->count; ++i) {
            if (!map->extents[i].lower_first &&
                !(file->opener_ns == ns ? ns->parent_could_setfcap :
                  namespace_file_capable(file, ns->parent, CAP_SETFCAP))) return false;
        }
    }
    if (map->count == 1 && map->extents[0].count == 1 && __kuid_val(ns->owner) == file->euid) {
        uint32_t id = user_namespace_id_to_kernel(ns->parent, group, map->extents[0].lower_first);
        if (id != UINT32_MAX && (group ?
            (__atomic_load_n(&ns->setgroups_denied, __ATOMIC_ACQUIRE) && id == file->egid) :
            id == file->euid)) return true;
    }
    unsigned capability = group ? CAP_SETGID : CAP_SETUID;
    return task_ns_capable(writer, ns->parent, capability) &&
           namespace_file_capable(file, ns->parent, capability);
}

/** @brief Validate and commit a setgroups policy using opener-authorized state.
 * @param file Borrowed capture. @param buffer Validated bounded input bytes.
 * @param length Exact write count below eight. @return Zero or negative errno.
 * The sole execution writer serializes this with GID map publication.
 */
static int namespace_write_setgroups(const struct user_namespace_file *file, const void *buffer,
                                     uint32_t length)
{
    if (!length || length >= 8) return -LINUX_EINVAL;
    const unsigned char *p = buffer;
    uint32_t size = 0;
    while (size < length && p[size]) ++size;
    bool allow = size >= 5 && !__builtin_memcmp(p, "allow", 5);
    uint32_t token = allow ? 5 : 4;
    if (!allow && (size < 4 || __builtin_memcmp(p, "deny", 4))) return -LINUX_EINVAL;
    for (uint32_t i = token; i < size; ++i) if (!namespace_space(p[i])) return -LINUX_EINVAL;
    struct user_namespace *ns = file->target;
    if (allow) return ns && __atomic_load_n(&ns->setgroups_denied, __ATOMIC_ACQUIRE) ? -LINUX_EPERM : 0;
    if (!ns || namespace_map(ns, true)) return -LINUX_EPERM;
    __atomic_store_n(&ns->setgroups_denied, true, __ATOMIC_RELEASE);
    return 0;
}

/** @copydoc user_namespace_file_write */
int user_namespace_file_write(const struct user_namespace_file *file, const struct task_struct *writer,
                             uint64_t offset, const void *buffer, uint32_t length, uint32_t *written)
{
    if (!written) return -LINUX_EINVAL;
    *written = 0;
    if (!file || !writer || (!buffer && length) || offset) return -LINUX_EINVAL;
    if (file->kind == USER_NAMESPACE_SETGROUPS) {
        int rc = namespace_write_setgroups(file, buffer, length);
        if (!rc) *written = length;
        return rc;
    }
    struct user_namespace *ns = file->target;
    bool group = file->kind == USER_NAMESPACE_GID_MAP;
    if (!ns || (file->opener_ns != ns && file->opener_ns != ns->parent)) return -LINUX_EPERM;
    if (length >= 4096) return -LINUX_EINVAL;
    if (namespace_map(ns, group) || !namespace_file_capable(file, ns, CAP_SYS_ADMIN)) return -LINUX_EPERM;
    struct id_map_input *map;
    int rc = namespace_parse_map(buffer, length, &map);
    if (rc) return rc;
    rc = -LINUX_EPERM;
    if (!namespace_map_permitted(file, writer, map)) goto fail;
    for (uint32_t i = 0; i < map->count; ++i) {
        struct uid_gid_extent *extent = &map->extents[i];
        uint32_t lower = namespace_range_to_kernel(ns->parent, group, extent->lower_first, extent->count);
        if (lower == UINT32_MAX) goto fail;
        extent->lower_first = lower;
    }
    rc = publish_map(group ? &ns->gid_map : &ns->uid_map, map);
    if (!rc) *written = length;
fail:
    kernel_free(map);
    return rc;
}

/** @copydoc user_namespace_file_close */
void user_namespace_file_close(struct user_namespace_file *file)
{
    if (!file) return;
    put_user_ns(file->target);
    put_user_ns(file->opener_ns);
    *file = (struct user_namespace_file){0};
}

#ifdef CONFIG_PROC_SYSCTL
static struct ctl_table userns_sysctls[] = {
    { .procname = "overflowuid", .mode = 0644, .data = &overflowuid, .maxlen = sizeof(int),
      .proc_handler = proc_dointvec_minmax, .extra1 = SYSCTL_ZERO, .extra2 = SYSCTL_MAXOLDUID },
    { .procname = "overflowgid", .mode = 0644, .data = &overflowgid, .maxlen = sizeof(int),
      .proc_handler = proc_dointvec_minmax, .extra1 = SYSCTL_ZERO, .extra2 = SYSCTL_MAXOLDUID },
};

static int __init userns_sysctl_init(void)
{
    register_sysctl_init("kernel", userns_sysctls);
    return 0;
}
subsys_initcall(userns_sysctl_init);
#endif
