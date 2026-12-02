/* SPDX-License-Identifier: Apache-2.0 */
/* Unreached host-fixture dependencies trap if invoked. */
/* Unreached non-UNIX routing branches in the socket-dispatch fixture. */
#define TRAP(name) __attribute__((noreturn)) void name(void) { __builtin_trap(); }
TRAP(kernel_object_insert) TRAP(kernel_object_remove) TRAP(kernel_wait_queue_init)
TRAP(kernel_wait_queue_wake_one) TRAP(net_socket_address) TRAP(net_socket_connect_fd)
TRAP(net_socket_get_timeout_ticks) TRAP(net_socket_open) TRAP(net_socket_pin_fd)
TRAP(net_socket_set_timeout_ticks) TRAP(net_socket_shutdown_fd) TRAP(syscall_packet)
TRAP(syscall_udp) TRAP(task_discard_file_fd)
TRAP(syscall_netlink)
TRAP(net_interface_device_option) TRAP(net_socket_accept_commit)
TRAP(net_socket_accept_peek) TRAP(net_socket_address6) TRAP(net_socket_bind6_fd)
TRAP(net_socket_bound_device) TRAP(net_socket_connect6_fd) TRAP(net_socket_family)
TRAP(net_socket_ipv6_option) TRAP(net_socket_is_listening) TRAP(net_socket_listen_fd)
TRAP(net_socket_ipv4_option)
TRAP(net_socket_namespace) TRAP(task_udp_namespace) TRAP(task_udp_send_ex)
TRAP(net_interface_get_config) TRAP(net_interface_for_ipv4)
TRAP(net_socket_nodelay) TRAP(net_socket_reuse) TRAP(net_socket_set_ipv6)
TRAP(net_socket_wait_readable)
