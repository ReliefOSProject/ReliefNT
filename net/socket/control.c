#include <reliefnt/net.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/netlink.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/socket_usercopy.h>
#include <linux/errno.h>
#include <linux/termios.h>
#include <linux/if.h>

/** @brief Dispatch network socket ioctls against the pinned open description.
 * @param file Borrowed socket OFD under execution ownership.
 * @param request Native ioctl number. @param address User argument address.
 * @return Zero, negative errno, or a user-memory prerequisite wait marker.
 * Netlink, UDP, TCP and raw/packet interface operations use the retained creation
 * network and its user owner.
 */
int task_net_control(struct task_file *file, uint32_t request, uint64_t address)
{
    if (!file || !(file->flags & TASK_FILE_FLAG_SOCKET_INET)) return -LINUX_ENOTTY;
    struct task_struct *task = sched_current_task();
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
    struct net *ns = NULL;
    if (file->kind == TASK_FILE_KIND_UDP) ns = task_udp_namespace(file);
    else if (file->kind == TASK_FILE_KIND_PACKET) ns = task_packet_namespace(file);
    else if (file->kind != TASK_FILE_KIND_PACKET && file->kind != TASK_FILE_KIND_NETLINK)
        ns = net_socket_namespace((int32_t)file->aux);
    if (request >= 0x8900 && request <= 0x89ff) {
        if (file->kind == TASK_FILE_KIND_NETLINK)
            return task_netlink_ioctl(file, request, address);
        return net_interface_ioctl(ns, request, address);
    }
    return -LINUX_ENOTTY;
}
