/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_TYPES_H
#define RELIEFNT_LINUX_TYPES_H
#include <uapi/linux/types.h>
#include <linux/bits.h>
#include <stdbool.h>
#include <stddef.h>

/* Kernel-only types for the x86-64 data model. headers_install exports
 * uapi/linux/types.h without allocator flags, addresses or list links. */
#ifndef __iomem
#define __iomem
#endif
typedef u16 umode_t;
#if defined(__KERNEL__) || !defined(__STDC_HOSTED__) || !__STDC_HOSTED__
typedef u32 dev_t;
typedef unsigned long ino_t;
typedef int pid_t;
#else
#include <sys/types.h>
#endif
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
struct hlist_head { struct hlist_node *first; };
struct hlist_node { struct hlist_node *next, **pprev; };
struct callback_head {
    struct callback_head *next;
    void (*func)(struct callback_head *);
} __attribute__((aligned(sizeof(void *))));
#define rcu_head callback_head
typedef void (*rcu_callback_t)(struct rcu_head *);
typedef void (*call_rcu_func_t)(struct rcu_head *, rcu_callback_t);
#endif
