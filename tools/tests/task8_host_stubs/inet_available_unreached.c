/* SPDX-License-Identifier: Apache-2.0 */
/** @file @brief Trap TCP receive boundaries in fixtures modeling only UDP/UNIX. */
#include <reliefnt/net.h>
#include <reliefnt/usercopy.h>

__attribute__((weak,noreturn)) int net_socket_available(int handle)
{ (void)handle;__builtin_trap(); }

__attribute__((weak,noreturn)) int net_socket_read_view(int32_t handle, struct net_tcp_read_view *view)
{ (void)handle; (void)view; __builtin_trap(); }

__attribute__((weak,noreturn)) int net_socket_copy_receive(int32_t handle, void *out,
    uint32_t length, uint32_t offset, bool peek)
{ (void)handle; (void)out; (void)length; (void)offset; (void)peek; __builtin_trap(); }

__attribute__((weak,noreturn)) int net_socket_wait_receive(int32_t handle, uint32_t cursor, uint32_t offset)
{ (void)handle; (void)cursor; (void)offset; __builtin_trap(); }

__attribute__((weak,noreturn)) int user_copy_from_task(struct task *task, void *out,
    uint64_t address, uint64_t length)
{ (void)task; (void)out; (void)address; (void)length; __builtin_trap(); }

__attribute__((weak,noreturn)) int user_copy_to_task(struct task *task, uint64_t address,
    const void *bytes, uint64_t length)
{ (void)task; (void)address; (void)bytes; (void)length; __builtin_trap(); }
