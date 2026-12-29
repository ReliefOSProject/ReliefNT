/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_TYPES_H
#define RELIEFNT_LINUX_TYPES_H
#include <uapi/linux/types.h>
#include <stdbool.h>
#include <stddef.h>

/* Kernel-only types for the x86-64 data model. headers_install exports
 * uapi/linux/types.h without allocator flags, addresses or list links. */
typedef u32 uid_t;
typedef u32 gid_t;
typedef intptr_t ssize_t;
typedef int64_t loff_t;
typedef unsigned int gfp_t;
typedef u64 dma_addr_t;
typedef u64 sector_t;
typedef u64 phys_addr_t;
typedef phys_addr_t resource_size_t;
struct list_head { struct list_head *next, *prev; };
#endif
