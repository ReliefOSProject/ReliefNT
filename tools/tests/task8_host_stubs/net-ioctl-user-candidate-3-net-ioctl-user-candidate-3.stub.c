/* SPDX-License-Identifier: Apache-2.0 */
/* Unreached host-fixture dependencies trap if invoked. */
#include <reliefnt/types.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/netlink.h>

struct net_namespace;
struct in6_addr;
struct net_ipv6_path;
struct task_file;
/** @brief Trap if the INET ioctl fixture reaches netlink interface control. */
__attribute__((noreturn)) int task_netlink_ioctl(struct task_file *file,
                                               uint32_t request, uint64_t address)
{
    (void)file;
    (void)request;
    (void)address;
    __builtin_trap();
}
/** @brief Trap if the fixture reaches unmodeled console_log. */
__attribute__((noreturn)) void console_log(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled copy_user_path. */
__attribute__((noreturn)) void copy_user_path(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled e1000_init. */
__attribute__((noreturn)) void e1000_init(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled e1000_poll. */
__attribute__((noreturn)) void e1000_poll(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled e1000_send. */
__attribute__((noreturn)) void e1000_send(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled kernel_poll_readiness_notify. */
__attribute__((noreturn)) void kernel_poll_readiness_notify(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled kernel_wait_queue_add. */
__attribute__((noreturn)) void kernel_wait_queue_add(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled kernel_wait_queue_init. */
__attribute__((noreturn)) void kernel_wait_queue_init(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled kernel_wait_queue_remove. */
__attribute__((noreturn)) void kernel_wait_queue_remove(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled kernel_wait_queue_wake_all. */
__attribute__((noreturn)) void kernel_wait_queue_wake_all(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled net_packet_input. */
__attribute__((noreturn)) void net_packet_input(void) { __builtin_trap(); }
/** @brief Trap if the ioctl-only fixture attempts hardware transmission. */
__attribute__((noreturn)) void netdev_send(void) { __builtin_trap(); }
/** @brief Trap if the ioctl-only fixture attempts hardware receive polling. */
__attribute__((noreturn)) void netdev_poll(void) { __builtin_trap(); }
/** @brief Trap if the ioctl-only fixture delivers a received packet frame. */
__attribute__((noreturn)) void net_packet_input_on(void) { __builtin_trap(); }
/** @brief Trap if the ioctl-only fixture delivers an IPv6 frame. */
__attribute__((noreturn)) void net_ipv6_input_on(struct net_namespace *ns, uint32_t ifindex,
                                                const uint8_t *frame, uint32_t length)
{
    (void)ns;
    (void)ifindex;
    (void)frame;
    (void)length;
    __builtin_trap();
}
/** @brief Trap if the ioctl-only fixture runs IPv6 discovery maintenance. */
__attribute__((noreturn)) bool net_ipv6_poll(void) { __builtin_trap(); }
/** @brief Trap if the ioctl-only fixture selects an IPv6 transport route. */
__attribute__((noreturn)) int net_ipv6_route(struct net_namespace *ns,
                                           const struct in6_addr *destination, uint32_t scope,
                                           const struct in6_addr *bound, struct net_ipv6_path *path)
{
    (void)ns;
    (void)destination;
    (void)scope;
    (void)bound;
    (void)path;
    __builtin_trap();
}
/** @brief Trap if the ioctl-only fixture computes an IPv6 transport checksum. */
__attribute__((noreturn)) void net_ipv6_checksum(void) { __builtin_trap(); }
/** @brief Trap if the ioctl-only fixture transmits an IPv6 packet. */
__attribute__((noreturn)) int net_ipv6_output(struct net_namespace *ns,
                                            const struct net_ipv6_path *path, uint8_t protocol,
                                            const void *data, uint32_t length, int hops,
                                            uint32_t flowinfo, bool dont_fragment, bool multicast_loop)
{
    (void)ns;
    (void)path;
    (void)protocol;
    (void)data;
    (void)length;
    (void)hops;
    (void)flowinfo;
    (void)dont_fragment;
    (void)multicast_loop;
    __builtin_trap();
}
/** @brief Trap if the ioctl-only fixture receives a UDP datagram. */
__attribute__((noreturn)) void net_udp_input_ex(struct net_namespace *ns,
    uint32_t source, uint32_t destination, uint16_t source_port, uint16_t destination_port,
    const void *data, uint32_t length, int ifindex, uint8_t ttl)
{
    (void)ns; (void)source; (void)destination; (void)source_port;
    (void)destination_port; (void)data; (void)length; (void)ifindex; (void)ttl;
    __builtin_trap();
}
/** @brief Trap if the fixture reaches unmodeled sched_sleep_current_until. */
__attribute__((noreturn)) void sched_sleep_current_until(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled storage_inode_deny_write. */
__attribute__((noreturn)) void storage_inode_deny_write(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled storage_inode_get. */
__attribute__((noreturn)) void storage_inode_get(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_packet_available. */
__attribute__((noreturn)) void task_packet_available(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_udp_available. */
__attribute__((noreturn)) int task_udp_available(struct task_file *file)
{ (void)file; __builtin_trap(); }
/** @brief Trap if the ioctl-only fixture queries netlink receive bytes. */
__attribute__((noreturn)) int task_netlink_available(const struct task_file *file)
{ (void)file; __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled time_set_wall_clock. */
__attribute__((noreturn)) void time_set_wall_clock(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled time_ticks. */
__attribute__((noreturn)) void time_ticks(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled time_uptime_ms. */
__attribute__((noreturn)) void time_uptime_ms(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_kernel_read. */
__attribute__((noreturn)) void vfs_kernel_read(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_path_get. */
__attribute__((noreturn)) void vfs_path_get(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_path_node. */
__attribute__((noreturn)) void vfs_path_node(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_path_same_inode. */
__attribute__((noreturn)) void vfs_path_same_inode(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_system_namespace. */
__attribute__((noreturn)) void vfs_system_namespace(void) { __builtin_trap(); }
