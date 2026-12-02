/* SPDX-License-Identifier: Apache-2.0 */
/* Descriptor fixtures model UNIX sockets, legacy PTYs and card event I/O.
 * Trap unmodeled routing and hardware branches if a test reaches them.
 * Real lock, descriptor, wait and VFS operations remain linked to production. */
#define UNREACHED(name) \
    /** @brief Reject a branch outside the descriptor fixture's model. */ \
    __attribute__((noreturn)) void name(void) { __builtin_trap(); }

UNREACHED(task_netlink_release)
UNREACHED(task_netlink_recv)
UNREACHED(task_netlink_send)
UNREACHED(task_netlink_poll)
UNREACHED(task_netlink_passcred)
UNREACHED(task_netlink_pktinfo)
UNREACHED(task_netlink_recv_staged)
UNREACHED(syscall_netlink)
UNREACHED(task_packet_address_size)
UNREACHED(task_udp_address_size)
UNREACHED(task_packet_recv_ex)
UNREACHED(task_udp_recv_ex)
UNREACHED(net_socket_family)
UNREACHED(net_socket_connect6_fd)
UNREACHED(net_socket_address6)
UNREACHED(net_socket_listen_fd)
UNREACHED(net_socket_accept_peek)
UNREACHED(net_socket_bind6_fd)
UNREACHED(net_socket_accept_commit)
UNREACHED(net_socket_bound_device)
UNREACHED(net_interface_device_option)
UNREACHED(net_socket_nodelay)
UNREACHED(net_socket_ipv6_option)
UNREACHED(net_socket_ipv4_option)
UNREACHED(net_socket_is_listening)
UNREACHED(net_socket_wait_readable)
UNREACHED(net_socket_reuse)
UNREACHED(drm_sync_ioctl)
UNREACHED(drm_sync_poll)
UNREACHED(devpts_slave_pty)
UNREACHED(devpts_resolve_ptmx)
UNREACHED(devpts_new_pty)
UNREACHED(task_pidfd_poll)
UNREACHED(task_pidfd_install)
UNREACHED(address_space_user_page_copyable)
UNREACHED(task_pipe_try_io)
