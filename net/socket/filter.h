/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SOCKET_FILTER_H
#define RELIEFNT_SOCKET_FILTER_H

#include <stdint.h>

struct socket_filter;
struct task_struct;

/** @brief Import and verify a native classic BPF socket filter.
 * @param task Current task under execution ownership.
 * @param address User address of a native sock_fprog.
 * @param length Socket option length.
 * @param result Receives the owned filter only on success.
 * @return Zero, Linux errno or a private usercopy retry result.
 */
int socket_filter_import(struct task_struct *task, uint64_t address, uint64_t length,
                         struct socket_filter **result);

/** @brief Run a verified filter over a complete datagram.
 * @param filter Borrowed filter, or NULL to admit the whole datagram.
 * @param data Kernel-owned datagram bytes.
 * @param length Datagram length.
 * @return Admitted length, including zero for a dropped datagram.
 */
uint32_t socket_filter_run(const struct socket_filter *filter, const void *data,
                           uint32_t length);

#endif
