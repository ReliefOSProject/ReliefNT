#include <reliefos/net_control.h>
#include <reliefnt/net.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/netlink.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/socket_usercopy.h>
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/tty.h>
#include <linux/if.h>

/** @brief Dispatch network socket ioctls against the pinned open description.
 * @param file Borrowed socket OFD under execution ownership.
 * @param request Native ioctl number. @param address User argument address.
 * @return Zero, negative errno, or a user-memory prerequisite wait marker.
 * Netlink, UDP, TCP and raw/packet interface operations use the retained creation
 * network and its user owner. Private global control in other networks returns EOPNOTSUPP.
 */
int task_net_control(struct task_file *file, uint32_t request, uint64_t address)
{
    if (!file || !(file->flags & TASK_FILE_FLAG_SOCKET_INET)) return -LINUX_ENOTTY;
    struct task *task = sched_current_task();
    if (request == FIONBIO) {
        int value;int rc=socket_user_import(task,address,&value,sizeof(value));if(rc)return rc;
        if (value) file->flags |= RELIEFOS_O_NONBLOCK;
        else file->flags &= ~RELIEFOS_O_NONBLOCK;
        return 0;
    }
    if (request == FIONREAD) {
        int rc=socket_user_prepare(task,address,sizeof(int),true);if(rc)return rc;
        if (!user_range_writable(address, sizeof(int))) return -LINUX_EFAULT;
        net_poll_packets();
        int bytes = file->kind == TASK_FILE_KIND_NETLINK ? task_netlink_available(file) :
            file->kind == TASK_FILE_KIND_PACKET ? task_packet_available(file) : file->kind == TASK_FILE_KIND_UDP ? task_udp_available(file) :
            net_socket_available((int32_t)file->aux);
        if (bytes < 0) return bytes;
        *(int *)(uintptr_t)address = bytes;
        return 0;
    }
    struct net_namespace *ns = NULL;
    if (file->kind == TASK_FILE_KIND_UDP) ns = task_udp_namespace(file);
    else if (file->kind == TASK_FILE_KIND_PACKET) ns = task_packet_namespace(file);
    else if (file->kind != TASK_FILE_KIND_PACKET && file->kind != TASK_FILE_KIND_NETLINK)
        ns = net_socket_namespace((int32_t)file->aux);
    if (request >= 0x8900 && request <= 0x89ff) {
        if (file->kind == TASK_FILE_KIND_NETLINK)
            return task_netlink_ioctl(file, request, address);
        return net_interface_ioctl(ns, request, address);
    }
    if (request != RELIEFOS_NET_CONTROL_IOCTL) return -LINUX_ENOTTY;
    if (ns) return -LINUX_EOPNOTSUPP;
    struct reliefos_net_control control;
    int rc=socket_user_import(task,address,&control,sizeof(control));if(rc)return rc;
    rc=socket_user_prepare(task,address,sizeof(control),true);if(rc)return rc;
    if(!user_range_writable(address,sizeof(control)))return -LINUX_EFAULT;
    if (control.version != RELIEFOS_NET_CONTROL_VERSION || control.reserved) return -LINUX_EINVAL;
    if (!task) return -LINUX_EPERM;
    bool change = control.operation == RELIEFOS_NET_CONTROL_DHCP ||
        (control.operation == RELIEFOS_NET_CONTROL_DNS_POLICY &&
         control.data.dns_policy.mode != RELIEFOS_NET_DNS_MODE_QUERY);
    if (change && !(task_initial_capabilities(task) & (1ULL << CAP_NET_ADMIN))) return -LINUX_EPERM;
    switch (control.operation) {
    case RELIEFOS_NET_CONTROL_CONFIG:
        control.result = net_get_config(&control.data.config);
        break;
    case RELIEFOS_NET_CONTROL_DNS_POLICY:
        control.result = net_set_dns_policy(&control.data.dns_policy);
        break;
    case RELIEFOS_NET_CONTROL_DHCP:
        /* DHCP is an upstream userspace client; there is no kernel fallback. */
        control.result = -LINUX_EOPNOTSUPP;
        break;
    case RELIEFOS_NET_CONTROL_PING:
        control.result = net_ping(&control.data.ping);
        break;
    case RELIEFOS_NET_CONTROL_CONNECTIONS: {
        struct reliefos_net_connection_list list = {
            .capacity = RELIEFOS_NET_SOCKET_MAX, .entries = control.data.connections.entries,
        };
        __builtin_memset(&control.data, 0, sizeof(control.data));
        control.result = net_connections(&list, task);
        control.data.connections.count = list.count;
        break;
    }
    default: return -LINUX_EOPNOTSUPP;
    }
    __builtin_memcpy((void *)(uintptr_t)address, &control, sizeof(control));
    return 0;
}
