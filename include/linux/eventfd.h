/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_EVENTFD_H
#define RELIEFNT_LINUX_EVENTFD_H
#include <uapi/linux/eventfd.h>
#include <linux/fs.h>
#define EFD_SEMAPHORE LINUX_EFD_SEMAPHORE
#define EFD_SHARED_FCNTL_FLAGS (LINUX_EFD_CLOEXEC | LINUX_EFD_NONBLOCK)
#define EFD_FLAGS_SET (EFD_SHARED_FCNTL_FLAGS | EFD_SEMAPHORE)
struct eventfd_ctx;
struct file *eventfd_fget(int fd);
struct eventfd_ctx *eventfd_ctx_fdget(int fd);
struct eventfd_ctx *eventfd_ctx_fileget(struct file *file);
void eventfd_ctx_put(struct eventfd_ctx *ctx);
void eventfd_signal_mask(struct eventfd_ctx *ctx, __poll_t mask);
static inline void eventfd_signal(struct eventfd_ctx *ctx) { eventfd_signal_mask(ctx, 0); }
#endif
