/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"

/** @brief Map one decimal mount identity from the writer's user namespace.
 * @param task Borrowed writer with stable credentials.
 * @param owner Filesystem scope, NULL for the initial namespace.
 * @param group True for a group identity.
 * @param require_owner True when the filesystem must represent the identity.
 * @param begin First value byte. @param end Exclusive value end.
 * @param out Receives the global identity on success.
 * @return Zero or EINVAL for syntax, overflow or an unmapped identity.
 */
static int mount_option_identity(const struct task_struct *task, struct user_namespace *owner,
                                  bool group, bool require_owner, const char *begin,
                                  const char *end, uint32_t *out)
{
    if (begin == end) return -RELIEFOS_EINVAL;
    uint32_t value = 0;
    for (const char *p = begin; p != end; ++p) {
        uint32_t digit = (uint32_t)(*p - '0');
        if (digit > 9 || value > (UINT32_MAX - digit) / 10) return -RELIEFOS_EINVAL;
        value = value * 10 + digit;
    }
    value = user_namespace_id_to_kernel(task->user_ns, group, value);
    if (value == UINT32_MAX || (require_owner &&
        user_namespace_id_from_kernel(owner, group, value) == UINT32_MAX)) return -RELIEFOS_EINVAL;
    *out = value;
    return 0;
}

/** @copydoc syscall_mount_options */
int syscall_mount_options(const struct task_struct *task, struct user_namespace *owner,
                            const char *filesystem, const char *options, char **out)
{
    *out = NULL;
    bool tmpfs = !__builtin_strcmp(filesystem, "tmpfs") || !__builtin_strcmp(filesystem, "devtmpfs");
    bool devpts = !__builtin_strcmp(filesystem, "devpts");
    bool proc = !__builtin_strcmp(filesystem, "proc");
    if (!options || !*options || (!tmpfs && !devpts && !proc)) return 0;
    char *mapped = kernel_malloc(VFS_PATH_MAX);
    if (!mapped) return -RELIEFOS_ENOMEM;
    size_t used = 0;
    int rc = 0;
    const char *item = options;
    while (*item) {
        const char *end = item;
        while (*end && *end != ',') ++end;
        size_t length = (size_t)(end - item);
        char digits[10];
        size_t count = 0;
        bool uid = length >= 4 && !__builtin_memcmp(item, "uid=", 4);
        bool gid = length >= 4 && !__builtin_memcmp(item, "gid=", 4);
        if (gid || (uid && !proc)) {
            uint32_t identity;
            rc = mount_option_identity(task, owner, gid, tmpfs, item + 4, end, &identity);
            if (rc) break;
            do {
                digits[count++] = (char)('0' + identity % 10);
                identity /= 10;
            } while (identity);
            length = 4 + count;
        }
        size_t separator = *end == ',';
        if (used + length + separator >= VFS_PATH_MAX) {
            rc = -RELIEFOS_EINVAL;
            break;
        }
        if (count) {
            __builtin_memcpy(mapped + used, item, 4);
            used += 4;
            while (count) mapped[used++] = digits[--count];
        } else {
            __builtin_memcpy(mapped + used, item, length);
            used += length;
        }
        if (separator) mapped[used++] = ',';
        item = end + separator;
    }
    if (rc) {
        kernel_free(mapped);
        return rc;
    }
    mapped[used] = 0;
    *out = mapped;
    return 0;
}
