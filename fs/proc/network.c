/* SPDX-License-Identifier: Apache-2.0 */
#define RELIEFNT_PROC_NETWORK_IMPLEMENTATION
#include "internal.h"
#include <reliefnt/heap.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/permissions.h>
#include <reliefnt/sched.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/user_namespace.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/fcntl.h>

static const char root[] = "/proc/sys/net";
static const char ipv4[] = "/proc/sys/net/ipv4";
static const char ping_range[] = "/proc/sys/net/ipv4/ping_group_range";
static const char conf[] = "/proc/sys/net/ipv6/conf";
static const char *const controls[NET_IPV6_CONTROL_COUNT] = {
    [NET_IPV6_DISABLE] = "disable_ipv6",
    [NET_IPV6_ACCEPT_RA] = "accept_ra",
    [NET_IPV6_HOP_LIMIT] = "hop_limit",
    [NET_IPV6_ADDR_GEN_MODE] = "addr_gen_mode",
    [NET_IPV6_USE_TEMPADDR] = "use_tempaddr",
};

struct proc_network_control {
    struct net_namespace *ns;
    uint32_t ifindex;
    enum net_ipv6_control control;
    bool ping_range;
};

/** @brief Resolve one intrinsic key inside a borrowed network.
 * @param name Nullable key. @param ns Borrowed scope.
 * @param out Optional target, without taking references.
 * @return File=1, directory=2, absent=0. Execution ownership pins interfaces.
 */
static int resolve(const char *name, struct net_namespace *ns,
                    struct proc_network_control *out)
{
    if (!name) return 0;
    if (!__builtin_strcmp(name, ipv4)) return 2;
    if (!__builtin_strcmp(name, ping_range)) {
        if (out) *out = (struct proc_network_control){.ns = ns, .ping_range = true};
        return 1;
    }
    if (!__builtin_strcmp(name, root) || !__builtin_strcmp(name, "/proc/sys/net/ipv6") ||
        !__builtin_strcmp(name, conf)) return 2;
    if (__builtin_strncmp(name, conf, sizeof(conf) - 1) || name[sizeof(conf) - 1] != '/') return 0;
    const char *interface = name + sizeof(conf);
    const char *end = interface;
    while (*end && *end != '/') ++end;
    size_t length = end - interface;
    if (!length || length >= NET_IF_NAME_LEN) return 0;
    char device[NET_IF_NAME_LEN];
    __builtin_memcpy(device, interface, length);
    device[length] = 0;
    uint32_t index;
    if (!__builtin_strcmp(device, "all")) index = NET_IPV6_CONF_ALL;
    else if (!__builtin_strcmp(device, "default")) index = NET_IPV6_CONF_DEFAULT;
    else {
        index = net_interface_index(ns, device);
        if (!index) return 0;
    }
    if (!*end) return 2;
    for (unsigned i = 0; i < NET_IPV6_CONTROL_COUNT; ++i) {
        if (__builtin_strcmp(end + 1, controls[i])) continue;
        if (out) *out = (struct proc_network_control){.ns = ns, .ifindex = index, .control = i};
        return 1;
    }
    return 0;
}

/** @brief Apply Linux network-sysctl root-equivalent access in the target scope.
 * @param target Borrowed network. @param task Current credentials.
 * @param access FS_ACCESS mask. @return Zero or EACCES, with no retained state.
 */
static int authorize(const struct net_namespace *target, const struct task *task,
                      uint32_t access)
{
    if (access & FS_ACCESS_EXEC) return -EACCES;
    if ((access & FS_ACCESS_WRITE) && (!task ||
        (task->euid && !task_ns_capable(task, target ? target->user_ns : NULL, CAP_NET_ADMIN))))
        return -EACCES;
    return 0;
}

/** @copydoc proc_network_kind */
int proc_network_kind(const char *name)
{
    struct task *task = sched_current_task();
    return resolve(name, task ? task->net_ns : NULL, NULL);
}

/** @copydoc proc_network_access */
int proc_network_access(const char *name, const struct task *task, uint32_t access)
{
    struct net_namespace *ns = task ? task->net_ns : NULL;
    if (resolve(name, ns, NULL) != 1) return -EOPNOTSUPP;
    return authorize(ns, task, access);
}

/** @copydoc proc_network_open */
int proc_network_open(const char *name, uint32_t flags, void **out)
{
    if (!out) return -EINVAL;
    *out = NULL;
    struct task *task = sched_current_task();
    struct proc_network_control target;
    if (resolve(name, task ? task->net_ns : NULL, &target) != 1) return -ENOENT;
    uint32_t access = (flags & LINUX_O_ACCMODE) == LINUX_O_RDONLY ? FS_ACCESS_READ : FS_ACCESS_WRITE;
    int rc = authorize(target.ns, task, access);
    if (rc) return rc;
    struct proc_network_control *state = kernel_malloc(sizeof(*state));
    if (!state) return -ENOMEM;
    *state = target;
    state->ns = net_namespace_get(target.ns);
    *out = state;
    return 0;
}

/** @copydoc proc_network_read */
int proc_network_read(void *value, struct text_stream *stream)
{
    const struct proc_network_control *state = value;
    int rc = authorize(state->ns, sched_current_task(), FS_ACCESS_READ);
    if (!rc && state->ping_range) {
        struct task *task = sched_current_task();
        uint32_t groups[2];
        net_ping_group_get(state->ns, groups);
        for (unsigned i = 0; i < 2; ++i) {
            text_unsigned(stream, user_namespace_id_from_kernel_munged(task ? task->user_ns : NULL,
                                                                        true, groups[i]));
            text_string(stream, i ? "\n" : "\t");
        }
        return 0;
    }
    int number;
    if (!rc) rc = net_ipv6_control_get(state->ns, state->ifindex, state->control, &number);
    if (!rc) {
        text_signed(stream, number);
        text_string(stream, "\n");
    }
    return rc;
}

/** @copydoc proc_network_emit */
int proc_network_emit(const char *name, struct text_stream *stream)
{
    struct task *task = sched_current_task();
    struct proc_network_control target;
    if (resolve(name, task ? task->net_ns : NULL, &target) != 1) return -ENOENT;
    return proc_network_read(&target, stream);
}

/** @brief Accept the whitespace delimiters used by Linux integer sysctls.
 * @param byte Input byte. @return True for ASCII whitespace.
 */
static bool space(unsigned char byte)
{
    return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\v' || byte == '\f';
}

/** @brief Parse a complete signed base-zero sysctl integer without overflow.
 * @param buffer Borrowed input. @param length Byte count. @param out Required output.
 * @return Zero or EINVAL. Failed parsing leaves the output unchanged.
 */
static int parse(const void *buffer, uint32_t length, int *out)
{
    if (!buffer || !length || length > 64) return -EINVAL;
    const unsigned char *bytes = buffer;
    uint32_t first = 0, last = length;
    while (first < last && space(bytes[first])) ++first;
    while (last > first && space(bytes[last - 1])) --last;
    bool negative = false;
    if (first < last && (bytes[first] == '+' || bytes[first] == '-')) negative = bytes[first++] == '-';
    if (first == last) return -EINVAL;
    unsigned base = 10;
    if (bytes[first] == '0') {
        base = 8;
        if (first + 1 < last && (bytes[first + 1] == 'x' || bytes[first + 1] == 'X')) {
            base = 16;
            first += 2;
        }
    }
    if (first == last) return -EINVAL;
    uint32_t number = 0, limit = (uint32_t)INT32_MAX + negative;
    for (; first < last; ++first) {
        unsigned byte = bytes[first], digit;
        if (byte >= '0' && byte <= '9') digit = byte - '0';
        else if (byte >= 'a' && byte <= 'f') digit = byte - 'a' + 10;
        else if (byte >= 'A' && byte <= 'F') digit = byte - 'A' + 10;
        else return -EINVAL;
        if (digit >= base || number > (limit - digit) / base) return -EINVAL;
        number = number * base + digit;
    }
    *out = negative ? -(int64_t)number : number;
    return 0;
}

static int parse_ping_range(const void *buffer, uint32_t length, uint32_t groups[2])
{
    const unsigned char *text = buffer;
    struct task *task = sched_current_task();
    for (unsigned i = 0; i < 2; ++i) {
        while (length && space(*text)) { ++text; --length; }
        uint32_t value = 0;
        if (!length || *text < '0' || *text > '9') return -EINVAL;
        do {
            unsigned digit = *text++ - '0';
            --length;
            if (value > (UINT32_MAX - digit) / 10u) return -EINVAL;
            value = value * 10u + digit;
        } while (length && *text >= '0' && *text <= '9');
        if (length && !space(*text)) return -EINVAL;
        groups[i] = user_namespace_id_to_kernel(task ? task->user_ns : NULL, true, value);
        if (groups[i] == UINT32_MAX) return -EINVAL;
    }
    while (length && space(*text)) { ++text; --length; }
    return length ? -EINVAL : 0;
}

/** @copydoc proc_network_write */
int proc_network_write(void *value, uint64_t offset, const void *buffer,
                        uint32_t length, uint32_t *written)
{
    if (!written) return -EINVAL;
    *written = 0;
    const struct proc_network_control *state = value;
    int rc = authorize(state->ns, sched_current_task(), FS_ACCESS_WRITE);
    if (rc) return rc;
    if (offset || !length) { *written = length; return 0; }
    if (state->ping_range) {
        uint32_t groups[2];
        rc = parse_ping_range(buffer, length, groups);
        if (rc) return rc;
        net_ping_group_set(state->ns, groups);
        *written = length;
        return 0;
    }
    int number;
    rc = parse(buffer, length, &number);
    if (!rc) rc = net_ipv6_control_set(state->ns, state->ifindex, state->control, number);
    if (!rc) *written = length;
    return rc;
}

/** @copydoc proc_network_close */
void proc_network_close(void *value)
{
    struct proc_network_control *state = value;
    if (!state) return;
    net_namespace_put(state->ns);
    kernel_free(state);
}

/** @copydoc proc_network_readdir */
int proc_network_readdir(const char *name, uint64_t *offset, struct reliefos_dir_entry *entry)
{
    if (proc_network_kind(name) != 2) return -ENOTDIR;
    *entry = (struct reliefos_dir_entry){.type = RELIEFOS_FS_TYPE_DIR};
    const char *leaf;
    if (!__builtin_strcmp(name, root)) {
        if (*offset >= 2) return 0;
        leaf = *offset ? "ipv6" : "ipv4";
    } else if (!__builtin_strcmp(name, ipv4)) {
        if (*offset) return 0;
        leaf = "ping_group_range";
        entry->type = RELIEFOS_FS_TYPE_FILE;
    } else if (!__builtin_strcmp(name, "/proc/sys/net/ipv6")) {
        if (*offset) return 0;
        leaf = "conf";
    } else if (!__builtin_strcmp(name, conf)) {
        if (*offset < 2) leaf = *offset ? "default" : "all";
        else {
            struct task *task = sched_current_task();
            struct net_namespace *ns = task ? task->net_ns : NULL;
            if (*offset - 2 > UINT32_MAX) return 0;
            uint32_t index = net_interface_next(ns, (uint32_t)(*offset - 2));
            if (!index || !net_interface_name(ns, index, entry->name)) return 0;
            *offset = (uint64_t)index + 2;
            return 1;
        }
    } else {
        if (*offset >= NET_IPV6_CONTROL_COUNT) return 0;
        leaf = controls[*offset];
        entry->type = RELIEFOS_FS_TYPE_FILE;
    }
    __builtin_memcpy(entry->name, leaf, __builtin_strlen(leaf) + 1);
    ++*offset;
    return 1;
}
