/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/user_namespace.h>
#include <reliefnt/heap.h>
#include <reliefnt/text_stream.h>
#include <linux/errno.h>

struct user_namespace_id_extent {
    uint32_t first;
    uint32_t lower_first;
    uint32_t count;
};

/** @brief One-shot map whose lower IDs are always global after publication. */
struct user_namespace_id_map {
    uint32_t count;
    struct user_namespace_id_extent extents[];
};

/** @brief Acquire an immutable map while its owning namespace is retained.
 * @param ns Borrowed noninitial namespace. @param group Select GID map.
 * @return Borrowed complete map or NULL before its single publication.
 */
static const struct user_namespace_id_map *namespace_map(const struct user_namespace *ns, bool group)
{
    return __atomic_load_n(group ? &ns->gid_map : &ns->uid_map, __ATOMIC_ACQUIRE);
}

/** @brief Translate a complete contiguous local range in a retained namespace.
 * @param ns Borrowed namespace, nullable for initial identity.
 * @param group Select GID map. @param first First local ID. @param count Range size.
 * @return First global ID or UINT32_MAX for a hole, boundary or invalid range.
 * No allocation or locks. A range must fit in a single parent extent.
 */
static uint32_t namespace_range_to_kernel(const struct user_namespace *ns, bool group,
                                          uint32_t first, uint32_t count)
{
    if (!count || (uint64_t)first + count > UINT32_MAX) return UINT32_MAX;
    if (!ns) return first;
    const struct user_namespace_id_map *map = namespace_map(ns, group);
    if (!map) return UINT32_MAX;
    for (uint32_t i = 0; i < map->count; ++i) {
        const struct user_namespace_id_extent *extent = &map->extents[i];
        if (first >= extent->first && (uint64_t)first + count <= (uint64_t)extent->first + extent->count)
            return extent->lower_first + first - extent->first;
    }
    return UINT32_MAX;
}

/** @copydoc user_namespace_id_to_kernel */
uint32_t user_namespace_id_to_kernel(const struct user_namespace *ns, bool group, uint32_t id)
{
    return namespace_range_to_kernel(ns, group, id, 1);
}

/** @copydoc user_namespace_id_from_kernel */
uint32_t user_namespace_id_from_kernel(const struct user_namespace *ns, bool group, uint32_t id)
{
    if (!ns || id == UINT32_MAX) return id;
    const struct user_namespace_id_map *map = namespace_map(ns, group);
    if (!map) return UINT32_MAX;
    for (uint32_t i = 0; i < map->count; ++i) {
        const struct user_namespace_id_extent *extent = &map->extents[i];
        if (id >= extent->lower_first && id - extent->lower_first < extent->count)
            return extent->first + id - extent->lower_first;
    }
    return UINT32_MAX;
}

/** @copydoc user_namespace_id_from_kernel_munged */
uint32_t user_namespace_id_from_kernel_munged(const struct user_namespace *ns, bool group,
                                            uint32_t id)
{
    uint32_t local = user_namespace_id_from_kernel(ns, group, id);
    return local == UINT32_MAX ? 65534 : local;
}

/** @copydoc user_namespace_may_setgroups */
bool user_namespace_may_setgroups(const struct user_namespace *ns)
{
    return !ns || (namespace_map(ns, true) &&
                   !__atomic_load_n(&ns->setgroups_denied, __ATOMIC_ACQUIRE));
}

/** @copydoc user_namespace_get */
struct user_namespace *user_namespace_get(struct user_namespace *ns)
{
    if (ns) __atomic_add_fetch(&ns->references, 1, __ATOMIC_RELAXED);
    return ns;
}

/** @copydoc user_namespace_put */
void user_namespace_put(struct user_namespace *ns)
{
    while (ns && !__atomic_sub_fetch(&ns->references, 1, __ATOMIC_ACQ_REL)) {
        struct user_namespace *parent = ns->parent;
        kernel_free(ns->uid_map);
        kernel_free(ns->gid_map);
        kernel_free(ns);
        ns = parent;
    }
}

/** @copydoc user_namespace_create */
int user_namespace_create(const struct task *creator, struct user_namespace **out)
{
    if (!out) return -LINUX_EINVAL;
    *out = NULL;
    if (!creator) return -LINUX_EINVAL;
    uint32_t level = creator->user_ns ? creator->user_ns->level + 1 : 1;
    if (level > 32) return -LINUX_ENOSPC;
    struct user_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return -LINUX_ENOMEM;
    *ns = (struct user_namespace){.references = 1,
        .parent = user_namespace_get(creator->user_ns),
        .owner = creator->euid, .level = level,
        .setgroups_denied = creator->user_ns &&
            __atomic_load_n(&creator->user_ns->setgroups_denied, __ATOMIC_ACQUIRE),
        .parent_could_setfcap = task_ns_capable(creator, creator->user_ns, CAP_SETFCAP)};
    *out = ns;
    return 0;
}

/** @copydoc user_namespace_file_open */
int user_namespace_file_open(struct user_namespace *target, const struct task *opener,
                            enum user_namespace_file_kind kind, bool write,
                            struct user_namespace_file *out)
{
    if (!out) return -LINUX_EINVAL;
    *out = (struct user_namespace_file){0};
    if (!opener || kind < USER_NAMESPACE_UID_MAP || kind > USER_NAMESPACE_SETGROUPS)
        return -LINUX_EINVAL;
    if (write && kind == USER_NAMESPACE_SETGROUPS && !task_ns_capable(opener, target, CAP_SYS_ADMIN))
        return -LINUX_EACCES;
    *out = (struct user_namespace_file){.target = user_namespace_get(target),
        .opener_ns = user_namespace_get(opener->user_ns), .euid = opener->euid,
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
        const struct user_namespace_id_map *map = file->target ? namespace_map(file->target, group) : NULL;
        const struct user_namespace *viewer = file->opener_ns;
        if (viewer == file->target && viewer) viewer = viewer->parent;
        uint32_t count = file->target ? (map ? map->count : 0) : 1;
        for (uint32_t i = 0; i < count; ++i) {
            struct user_namespace_id_extent extent = map ? map->extents[i] :
                (struct user_namespace_id_extent){0, 0, UINT32_MAX};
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
static int namespace_parse_map(const void *bytes, uint32_t length, struct user_namespace_id_map **out)
{
    *out = NULL;
    if (!length || length >= 4096) return -LINUX_EINVAL;
    uint32_t capacity = length / 6 + 1;
    if (capacity > 340) capacity = 340;
    struct user_namespace_id_map *map = kernel_malloc(sizeof(*map) + capacity * sizeof(map->extents[0]));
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
        struct user_namespace_id_extent extent;
        if (namespace_parse_id(&p, line_end, &extent.first) || p == line_end || !namespace_space(*p) ||
            namespace_parse_id(&p, line_end, &extent.lower_first) || p == line_end || !namespace_space(*p) ||
            namespace_parse_id(&p, line_end, &extent.count)) goto fail;
        while (p < line_end && namespace_space(*p)) ++p;
        if (p != line_end || !extent.count || (uint64_t)extent.first + extent.count > UINT32_MAX ||
            (uint64_t)extent.lower_first + extent.count > UINT32_MAX) goto fail;
        for (uint32_t i = 0; i < map->count; ++i) {
            const struct user_namespace_id_extent *other = &map->extents[i];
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
static bool namespace_map_permitted(const struct user_namespace_file *file, const struct task *writer,
                                     const struct user_namespace_id_map *map)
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
    if (map->count == 1 && map->extents[0].count == 1 && ns->owner == file->euid) {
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
int user_namespace_file_write(const struct user_namespace_file *file, const struct task *writer,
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
    struct user_namespace_id_map *map;
    int rc = namespace_parse_map(buffer, length, &map);
    if (rc) return rc;
    rc = -LINUX_EPERM;
    if (!namespace_map_permitted(file, writer, map)) goto fail;
    for (uint32_t i = 0; i < map->count; ++i) {
        struct user_namespace_id_extent *extent = &map->extents[i];
        uint32_t lower = namespace_range_to_kernel(ns->parent, group, extent->lower_first, extent->count);
        if (lower == UINT32_MAX) goto fail;
        extent->lower_first = lower;
    }
    __atomic_store_n(group ? &ns->gid_map : &ns->uid_map, map, __ATOMIC_RELEASE);
    *written = length;
    return 0;
fail:
    kernel_free(map);
    return rc;
}

/** @copydoc user_namespace_file_close */
void user_namespace_file_close(struct user_namespace_file *file)
{
    if (!file) return;
    user_namespace_put(file->target);
    user_namespace_put(file->opener_ns);
    *file = (struct user_namespace_file){0};
}
