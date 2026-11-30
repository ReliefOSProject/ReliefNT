/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/sched.h>
#include <reliefnt/socket_usercopy.h>
#include <reliefnt/usercopy.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/socket.h>

/** @brief Apply Linux named or numeric binding for one socket's bound index.
 * @param ns Borrowed creating network, NULL for the initial network.
 * @param set Update when true, query otherwise.
 * @param option SO_BINDTODEVICE or SO_BINDTOIFINDEX.
 * @param address User name or native int buffer.
 * @param length Input byte count for updates, user socklen_t pointer for queries.
 * @param index Current bound device; changed only after a successful update.
 * @return Zero or negative errno. User memory is copied with the socket helpers
 * under execution ownership. Updating a bound socket requires CAP_NET_RAW in
 * the network owner user namespace. No provider pointer escapes.
 */
int net_interface_device_option(struct net_namespace *ns, bool set, uint32_t option,
                                uint64_t address, uint64_t length, uint32_t *index)
{
    if (!index) return -LINUX_EINVAL;
    struct task *task = sched_current_task();
    char name[NET_IF_NAME_LEN] = {0};
    if (set) {
        uint32_t size = (uint32_t)length;
        if ((int32_t)size < 0) return -LINUX_EINVAL;
        if (!task) return -LINUX_EPERM;
        uint32_t selected;
        if (option == SO_BINDTOIFINDEX) {
            int value;
            if (size < sizeof(value)) return -LINUX_EINVAL;
            int result = socket_user_import(task, address, &value, sizeof(value));
            if (result) return result;
            if (value < 0) return -LINUX_EINVAL;
            selected = (uint32_t)value;
        } else {
            if (size >= sizeof(name)) size = sizeof(name) - 1;
            if (size) {
                int result = socket_user_import(task, address, name, size);
                if (result) return result;
            }
            selected = name[0] ? net_interface_index(ns, name) : 0;
            if (name[0] && !selected) return -LINUX_ENODEV;
        }
        if (*index && !task_ns_capable(task, ns ? ns->user_ns : NULL, CAP_NET_RAW)) return -LINUX_EPERM;
        *index = selected;
        return 0;
    }
    uint32_t capacity;
    int result = socket_user_length(task, length, &capacity);
    if (result) return result;
    if ((int32_t)capacity < 0) return -LINUX_EINVAL;
    if (option == SO_BINDTOIFINDEX) {
        uint32_t size = capacity < sizeof(*index) ? capacity : sizeof(*index);
        result = socket_user_prepare(task, address, size, true);
        if (result) return result;
        if (size) {
            if (!user_range_writable(address, size)) return -LINUX_EFAULT;
            __builtin_memcpy((void *)(uintptr_t)address, index, size);
        }
        *(uint32_t *)(uintptr_t)length = size;
        return 0;
    }
    uint32_t size = 0;
    if (*index) {
        if (capacity < sizeof(name)) return -LINUX_EINVAL;
        if (!net_interface_name(ns, *index, name)) return -LINUX_ENODEV;
        while (size < sizeof(name) && name[size]) ++size;
        ++size;
    }
    if (size) {
        result = socket_user_prepare(task, address, size, true);
        if (result) return result;
        if (!user_range_writable(address, size)) return -LINUX_EFAULT;
        __builtin_memcpy((void *)(uintptr_t)address, name, size);
    }
    *(uint32_t *)(uintptr_t)length = size;
    return 0;
}
