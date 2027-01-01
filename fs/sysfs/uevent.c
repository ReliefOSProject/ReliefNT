/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/netlink.h>
#include <linux/errno.h>

#define SYSFS_UEVENT_BUFFER_SIZE 2048u
#define SYSFS_UEVENT_PROPERTIES_MAX 63u

/** @brief Accept the ASCII words used by Linux synthetic event arguments.
 * @param value One input byte. @return True for an ASCII letter or digit.
 */
static bool sysfs_uevent_alnum(char value)
{
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'z') ||
           (value >= 'A' && value <= 'Z');
}

/** @brief Decode a Linux action, optional UUID and alphanumeric KEY=VALUE arguments.
 * @param buffer Validated bytes. @param length Byte count.
 * @param action Receives a validated kobject action.
 * @param properties Receives NUL-separated SYNTH_UUID and SYNTH_ARG_ properties.
 * @return Zero or EINVAL with no event emitted. The bounded caller buffer is borrowed.
 */
static int sysfs_parse_uevent(const void *buffer, uint32_t length, char action[8],
                              struct text_stream *properties)
{
    const char *bytes = buffer;
    if (length && (bytes[length - 1] == '\n' || bytes[length - 1] == '\0')) --length;
    uint32_t split = 0;
    while (split < length && bytes[split] != ' ') ++split;
    if (!split || split >= 8) return -EINVAL;
    __builtin_memcpy(action, bytes, split);
    action[split] = 0;
    static const char *const actions[] = {
        "add", "remove", "change", "move", "online", "offline", "bind", "unbind"
    };
    bool valid = false;
    for (unsigned i = 0; i < sizeof(actions) / sizeof(actions[0]); ++i)
        if (__builtin_strlen(actions[i]) == split && !__builtin_memcmp(action, actions[i], split))
            valid = true;
    if (!valid) return -EINVAL;
    if (split == length) {
        text_bytes(properties, "SYNTH_UUID=0", sizeof("SYNTH_UUID=0"));
        return 0;
    }

    uint32_t cursor = split + 1;
    if (length - cursor < 36) return -EINVAL;
    for (unsigned i = 0; i < 36; ++i) {
        char value = bytes[cursor + i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (value != '-') return -EINVAL;
        } else if (!((value >= '0' && value <= '9') ||
                     (value >= 'a' && value <= 'f') || (value >= 'A' && value <= 'F'))) {
            return -EINVAL;
        }
    }
    text_string(properties, "SYNTH_UUID=");
    text_bytes(properties, bytes + cursor, 36);
    text_bytes(properties, "", 1);
    cursor += 36;
    unsigned variables = 1;
    while (cursor < length) {
        if (bytes[cursor++] != ' ') return -EINVAL;
        uint32_t key = cursor;
        while (cursor < length && sysfs_uevent_alnum(bytes[cursor])) ++cursor;
        if (cursor == key || cursor == length || bytes[cursor++] != '=') return -EINVAL;
        uint32_t value = cursor;
        while (cursor < length && sysfs_uevent_alnum(bytes[cursor])) ++cursor;
        if (cursor == value || ++variables > SYSFS_UEVENT_PROPERTIES_MAX) return -EINVAL;
        text_string(properties, "SYNTH_ARG_");
        text_bytes(properties, bytes + key, cursor - key);
        text_bytes(properties, "", 1);
        if (properties->position > properties->capacity) return -EINVAL;
    }
    return 0;
}

/** @brief Copy live device properties and publish a completely validated synthetic event.
 * @param instance Borrowed sysfs view. @param path Canonical uevent key.
 * @param action Validated action. @param synthetic Bounded encoded synthetic properties.
 * @return Zero or negative lookup/size errno with no event on failure.
 * Execution ownership stabilizes inventory. Network events retain the mount's scope.
 */
static int sysfs_device_uevent(void *instance, const char *path, const char *action,
                               struct text_stream *synthetic)
{
    char sibling[RELIEFOS_FS_PATH_LEN], subsystem[RELIEFOS_FS_PATH_LEN];
    size_t size = __builtin_strlen(path);
    if (size + sizeof("subsystem") - sizeof("uevent") >= sizeof(sibling)) return -ENAMETOOLONG;
    __builtin_memcpy(sibling, path, size - 6);
    __builtin_memcpy(sibling + size - 6, "subsystem", sizeof("subsystem"));
    int rc = sysfs_readlink_instance(instance, sibling, subsystem, sizeof(subsystem) - 1);
    if (rc < 0) return rc;
    if ((uint32_t)rc >= sizeof(subsystem) - 1) return -E2BIG;
    subsystem[rc] = 0;
    const char *name = subsystem;
    for (const char *p = subsystem; *p; ++p)
        if (*p == '/') name = p + 1;
    if (!*name) return -EINVAL;
    sibling[size - 7] = 0;
    const char *devpath = sibling + 4;

    /* Include the netlink envelope and the longest decimal sequence number. */
    size_t envelope = 2 * __builtin_strlen(action) + 2 * __builtin_strlen(devpath) +
        __builtin_strlen(name) + sizeof("@") + sizeof("ACTION=") + sizeof("DEVPATH=") +
        sizeof("SUBSYSTEM=") + sizeof("SEQNUM=") + 20;
    if (envelope + synthetic->written >= synthetic->capacity) return -E2BIG;
    uint32_t capacity = synthetic->capacity - envelope - synthetic->written;
    char *properties = synthetic->buffer;
    char *suffix = properties + synthetic->capacity - synthetic->written;
    __builtin_memmove(suffix, properties, synthetic->written);
    uint32_t count = 0;
    rc = sysfs_read_instance(instance, path, 0, properties, capacity + 1, &count);
    if (rc) return rc;
    if (count > capacity) return -E2BIG;
    if (count && properties[count - 1] != '\n' && properties[count - 1] != '\0') {
        if (count == capacity) return -E2BIG;
        properties[count++] = 0;
    }
    for (uint32_t i = 0; i < count; ++i)
        if (properties[i] == '\n') properties[i] = 0;
    __builtin_memmove(properties + count, suffix, synthetic->written);
    count += synthetic->written;
    /* Linux reserves the final envp slot for NULL. The envelope adds
     * ACTION, DEVPATH, SUBSYSTEM and SEQNUM to these device properties.
     */
    unsigned variables = 4;
    for (uint32_t i = 0; i < count; ++i)
        if (!properties[i] && ++variables > SYSFS_UEVENT_PROPERTIES_MAX) return -E2BIG;
    if (sysfs_network_uevent_key(path)) {
        struct net_namespace *ns = ((struct sysfs_instance *)instance)->net_ns;
        netlink_uevent_network(ns, action, devpath, name, properties, count);
    } else {
        netlink_uevent_device(action, devpath, name, properties, count);
    }
    return 0;
}

/** @copydoc sysfs_write_instance */
int sysfs_write_instance(void *instance, const char *path, uint64_t offset,
                          const void *buffer, uint32_t length, uint32_t *written)
{
    *written = 0;
    if (power_sysfs_key(path))
        return power_sysfs_write(path, offset, buffer, length, written);
    if (!sysfs_uevent_key(path))
        return sysfs_parameter_write(path, offset, buffer, length, written);
    char action[8], buffer_properties[SYSFS_UEVENT_BUFFER_SIZE];
    struct text_stream properties = {
        .buffer = buffer_properties, .capacity = sizeof(buffer_properties)
    };
    int rc = sysfs_parse_uevent(buffer, length, action, &properties);
    if (!rc) rc = sysfs_device_uevent(instance, path, action, &properties);
    if (!rc) *written = length;
    return rc;
}
