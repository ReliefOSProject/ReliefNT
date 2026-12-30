#include <reliefnt/types.h>
#include <reliefnt/kmsg.h>
short printk_stream_poll(uint64_t *generation)
{
    (void)generation;
    __builtin_trap();
}

/* The fixture only installs sockets, so device classification is always false. */
struct task_file;
struct character_file;
struct task;
struct iovec;
int task_device_is(const struct task_file *file, uint32_t kind)
{
    (void)file;
    (void)kind;
    return 0;
}

/* Unused fixture dependencies trap if reached. */
int kmsg_write_record(const char *buffer, size_t length, uint64_t *write_limit)
{
    (void)write_limit;
    (void)buffer;
    (void)length;
    __builtin_trap();
}
__attribute__((noreturn)) void task_netlink_recv(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_recv_staged(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_send(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_cancel_wait(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_passcred(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_netlink_pktinfo(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_socket_available(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_socket_poll_fd(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_socket_recv(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_socket_peek(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_socket_send(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_interface_is_up(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_interface_get(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_interface_mtu(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_interface_mac(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_interface_transmit(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_socket_wait_readable(void) { __builtin_trap(); }
__attribute__((noreturn)) void net_socket_wait_writable(void) { __builtin_trap(); }
__attribute__((noreturn)) void address_space_user_page_flags(void) { __builtin_trap(); }
__attribute__((noreturn)) void address_space_user_page_phys(void) { __builtin_trap(); }
__attribute__((noreturn)) void character_file_has_readv(void) { __builtin_trap(); }
__attribute__((noreturn)) void character_file_readv(void) { __builtin_trap(); }
/** @brief Trap an unexpected character-device writev query in this socket fixture.
 * @param handle Unused character handle. @return Does not return.
 */
bool character_file_has_writev(const struct character_file *handle)
{
    (void)handle;
    __builtin_trap();
}

/** @brief Trap an unexpected character-device vector write in this socket fixture.
 * @param handle Unused handle. @param task Caller. @param file OFD.
 * @param vectors Imported vectors. @param count Vector count.
 * @param positional Whether position applies. @param position Offset.
 * @param flags Write flags. @return Does not return.
 */
int64_t character_file_writev(struct character_file *handle, struct task *task,
                                struct task_file *file, const struct iovec *vectors,
                                uint64_t count, bool positional, uint64_t position, uint64_t flags)
{
    (void)handle;
    (void)task;
    (void)file;
    (void)vectors;
    (void)count;
    (void)positional;
    (void)position;
    (void)flags;
    __builtin_trap();
}
__attribute__((noreturn)) void clear_task_file(void) { __builtin_trap(); }
__attribute__((noreturn)) void device_user_page_get(void) { __builtin_trap(); }
__attribute__((noreturn)) void device_user_page_put(void) { __builtin_trap(); }
__attribute__((noreturn)) void kernel_object_lookup(void) { __builtin_trap(); }
char kernel_objects[8];
__attribute__((noreturn)) void kernel_wait_queue_add(void) { __builtin_trap(); }
__attribute__((noreturn)) void kernel_wait_queue_remove(void) { __builtin_trap(); }
__attribute__((noreturn)) void kernel_wait_queue_wake_all(void) { __builtin_trap(); }
__attribute__((noreturn)) void mm_free_page(void) { __builtin_trap(); }
__attribute__((noreturn)) void mm_page_refcount(void) { __builtin_trap(); }
__attribute__((noreturn)) void mm_phys_to_virt(void) { __builtin_trap(); }
__attribute__((noreturn)) void mm_retain_page(void) { __builtin_trap(); }
__attribute__((noreturn)) void page_cache_mark_shared_writable(void) { __builtin_trap(); }
__attribute__((noreturn)) void page_cache_release(void) { __builtin_trap(); }
__attribute__((noreturn)) void page_cache_retain(void) { __builtin_trap(); }
__attribute__((noreturn)) void paging_writable_alias_add(void) { __builtin_trap(); }
__attribute__((noreturn)) void paging_writable_alias_remove(void) { __builtin_trap(); }
__attribute__((noreturn)) void proc_account_file(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_block_current(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_current_pid(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_find(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_signal_user_task(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_socket_stage(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_socket_stage_set(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_socket_stage_take(void) { __builtin_trap(); }
__attribute__((noreturn)) void sched_task_identity_put(void) { __builtin_trap(); }
__attribute__((noreturn)) void syscall_regular_io(void) { __builtin_trap(); }
__attribute__((noreturn)) void syscall_unix_address(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_descriptor_for_fd(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_file_get(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_file_put(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_file_reference(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_pty_export_fd(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_pty_for_io(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_pty_import_fd(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_pty_release_entry(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_regular_io_stage_cancel(void) { __builtin_trap(); }
__attribute__((noreturn)) void task_signalfd_readv(void) { __builtin_trap(); }
__attribute__((noreturn)) void vfs_path_node(void) { __builtin_trap(); }
__attribute__((noreturn)) void vfs_path_same_inode(void) { __builtin_trap(); }
__attribute__((noreturn)) void vfs_system_namespace(void) { __builtin_trap(); }
