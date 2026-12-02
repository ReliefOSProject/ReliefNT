/* SPDX-License-Identifier: Apache-2.0 */
/** @file @brief Trap branches outside the real TCP recvfrom control. */
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void address_space_user_page_flags(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void address_space_user_page_phys(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void clear_task_file(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void device_user_page_get(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void device_user_page_put(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void kernel_object_insert(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void kernel_object_lookup(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void kernel_object_remove(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void kernel_objects(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void kernel_wait_queue_wake_one(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void mm_free_page(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void mm_page_refcount(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void mm_phys_to_virt(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void mm_retain_page(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void page_cache_mark_shared_writable(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void page_cache_release(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void page_cache_retain(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void paging_writable_alias_add(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void paging_writable_alias_remove(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void sched_find(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void sched_signal_user_task(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void sched_socket_stage(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void sched_socket_stage_set(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void sched_socket_stage_take(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void syscall_packet(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void syscall_socket_mmsg(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void syscall_udp(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void syscall_unix_address(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_descriptor_for_fd(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_file_for_fd(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_file_get(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_file_put(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_file_reference(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_packet_address_size(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_pty_export_fd(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_pty_import_fd(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void task_pty_release_entry(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void vfs_path_node(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void vfs_path_put(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void vfs_path_same_inode(void) { __builtin_trap(); }
/** @brief Trap an unrelated branch. */
__attribute__((noreturn)) void vfs_system_namespace(void) { __builtin_trap(); }

/* Unrelated branches retained by the real socket-creation rollback probe. */
__attribute__((noreturn)) void time_clock_get(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_passcred(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_pktinfo(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_udp_address_size(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_recv_staged(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_packet_recv_ex(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_udp_recv_ex(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_cancel_wait(void) { __builtin_trap(); }
__attribute__((noreturn)) void syscall_netlink(void) { __builtin_trap(); }
/** @brief Trap UDP ancillary sending in the TCP-only syscall fixture. */
__attribute__((noreturn)) void task_udp_send_ex(void) { __builtin_trap(); }
/** @brief Trap UDP scope lookup in the TCP-only syscall fixture. */
__attribute__((noreturn)) void task_udp_namespace(void) { __builtin_trap(); }
