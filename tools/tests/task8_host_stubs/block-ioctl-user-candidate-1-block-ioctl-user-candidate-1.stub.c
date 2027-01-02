/* SPDX-License-Identifier: Apache-2.0 */
/* Unreached host-fixture dependencies trap if invoked. */
#include <reliefnt/types.h>
#include <reliefnt/net.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/net_udp.h>

struct net_namespace;
struct net_namespace *task_udp_namespace(const struct task_file *file)
{
    (void)file;
    __builtin_trap();
}
struct net_namespace *task_packet_namespace(const struct task_file *file)
{
    (void)file;
    __builtin_trap();
}
struct net_namespace *net_socket_namespace(int32_t handle)
{
    (void)handle;
    __builtin_trap();
}
/** @brief Trap if the block-only fixture reads VT keyboard flags. */
__attribute__((noreturn)) void input_vt_lock_flags(void) { __builtin_trap(); }
/** @brief Trap if the block-only fixture changes VT keyboard flags. */
__attribute__((noreturn)) void input_vt_set_lock_flags(void) { __builtin_trap(); }
/** @brief Trap if the block-only fixture reaches PTY number lookup. */
__attribute__((noreturn)) uint32_t pty_number(uint32_t pty_id)
{
    (void)pty_id;
    __builtin_trap();
}
/** @brief Trap if the block-only fixture reaches pipe byte accounting. */
__attribute__((noreturn)) void task_pipe_available(void) { __builtin_trap(); }
/** @brief Trap if the block-only fixture reaches network interface control. */
int net_interface_ioctl(struct net_namespace *ns, uint32_t request, uint64_t address)
{
    (void)ns;
    (void)request;
    (void)address;
    __builtin_trap();
}
/** @brief Trap if the block-only fixture reaches Internet socket family lookup. */
__attribute__((noreturn)) void task_inet_family(void) { __builtin_trap(); }
/** @brief Trap if the block-only fixture reaches IPv6 interface control. */
__attribute__((noreturn)) int net_ipv6_interface_ioctl(struct net_namespace *ns,
                                                       uint32_t request, uint64_t address)
{
    (void)ns;
    (void)request;
    (void)address;
    __builtin_trap();
}
/** @brief Trap if the size-only fixture reaches registered block geometry. */
__attribute__((noreturn)) void block_device_info(void) { __builtin_trap(); }
/** @brief Trap if the size-only fixture reaches block sequence querying. */
__attribute__((noreturn)) void block_device_sequence(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled address_space_user_page_flags. */
__attribute__((noreturn)) void address_space_user_page_flags(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled address_space_user_page_readable. */
__attribute__((noreturn)) void address_space_user_page_readable(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled address_space_user_page_writable. */
__attribute__((noreturn)) void address_space_user_page_writable(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled copy_user_path. */
__attribute__((noreturn)) void copy_user_path(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled framebuffer_blit. */
__attribute__((noreturn)) void framebuffer_blit(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled framebuffer_fbdev_get_fix_info. */
__attribute__((noreturn)) void framebuffer_fbdev_get_fix_info(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled framebuffer_get. */
__attribute__((noreturn)) void framebuffer_get(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled framebuffer_present_region. */
__attribute__((noreturn)) void framebuffer_present_region(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled framebuffer_rect. */
__attribute__((noreturn)) void framebuffer_rect(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled kernel_wait_queue_remove. */
__attribute__((noreturn)) void kernel_wait_queue_remove(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled mm_user_stack_readable_extent. */
__attribute__((noreturn)) void mm_user_stack_readable_extent(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled paging_user_entry_kind. */
__attribute__((noreturn)) void paging_user_entry_kind(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_acquire_controlling. */
__attribute__((noreturn)) void pty_acquire_controlling(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_check_change. */
__attribute__((noreturn)) void pty_check_change(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_detach_controlling. */
__attribute__((noreturn)) void pty_detach_controlling(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_flush. */
__attribute__((noreturn)) void pty_flush(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_flush_input. */
__attribute__((noreturn)) void pty_flush_input(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_get_foreground_pgid. */
__attribute__((noreturn)) void pty_get_foreground_pgid(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_get_linux_winsize. */
__attribute__((noreturn)) void pty_get_linux_winsize(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_get_lock. */
__attribute__((noreturn)) void pty_get_lock(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_get_packet_mode. */
__attribute__((noreturn)) void pty_get_packet_mode(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_get_session. */
__attribute__((noreturn)) void pty_get_session(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_get_termios. */
__attribute__((noreturn)) void pty_get_termios(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_is_active. */
__attribute__((noreturn)) void pty_is_active(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_is_hungup. */
__attribute__((noreturn)) void pty_is_hungup(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_set_foreground_pgid. */
__attribute__((noreturn)) void pty_set_foreground_pgid(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_set_linux_winsize. */
__attribute__((noreturn)) void pty_set_linux_winsize(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_set_lock. */
__attribute__((noreturn)) void pty_set_lock(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_set_packet_mode. */
__attribute__((noreturn)) void pty_set_packet_mode(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_set_termios. */
__attribute__((noreturn)) void pty_set_termios(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_active. */
__attribute__((noreturn)) void pty_vt_active(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_generation. */
__attribute__((noreturn)) void pty_vt_generation(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_get_keyboard_mode. */
__attribute__((noreturn)) void pty_vt_get_keyboard_mode(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_get_mode. */
__attribute__((noreturn)) void pty_vt_get_mode(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_graphical. */
__attribute__((noreturn)) void pty_vt_graphical(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_graphical_active. */
__attribute__((noreturn)) void pty_vt_graphical_active(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_number. */
__attribute__((noreturn)) void pty_vt_number(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_release_display. */
__attribute__((noreturn)) void pty_vt_release_display(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_set_graphics. */
__attribute__((noreturn)) void pty_vt_set_graphics(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_set_keyboard_mode. */
__attribute__((noreturn)) void pty_vt_set_keyboard_mode(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_set_mode. */
__attribute__((noreturn)) void pty_vt_set_mode(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_switch. */
__attribute__((noreturn)) void pty_vt_switch(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled pty_vt_wait_active. */
__attribute__((noreturn)) void pty_vt_wait_active(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled sched_task_vma_at. */
__attribute__((noreturn)) void sched_task_vma_at(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled sched_task_vma_capacity. */
__attribute__((noreturn)) void sched_task_vma_capacity(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled storage_disk_block_reread. */
__attribute__((noreturn)) void storage_disk_block_reread(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled storage_inode_deny_write. */
__attribute__((noreturn)) void storage_inode_deny_write(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled storage_inode_get. */
__attribute__((noreturn)) void storage_inode_get(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled storage_inode_stat. */
__attribute__((noreturn)) void storage_inode_stat(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled syscall_driver_control. */
__attribute__((noreturn)) void syscall_driver_control(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled syscall_fbdev_put_var. */
__attribute__((noreturn)) void syscall_fbdev_put_var(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_device_is. */
__attribute__((noreturn)) void task_device_is(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_net_control. */
__attribute__((noreturn)) void task_net_control(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_pty_for_io. */
__attribute__((noreturn)) void task_pty_for_io(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_pty_status. */
__attribute__((noreturn)) void task_pty_status(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_pty_stream_for_fd. */
__attribute__((noreturn)) void task_pty_stream_for_fd(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_socket_ioctl. */
__attribute__((noreturn)) void task_socket_ioctl(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled task_vt_query_ioctl. */
__attribute__((noreturn)) void task_vt_query_ioctl(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_path_get. */
__attribute__((noreturn)) void vfs_path_get(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_path_node. */
__attribute__((noreturn)) void vfs_path_node(void) { __builtin_trap(); }
/** @brief Trap if the fixture reaches unmodeled vfs_path_same_inode. */
__attribute__((noreturn)) void vfs_path_same_inode(void) { __builtin_trap(); }
