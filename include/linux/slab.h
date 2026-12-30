/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_SLAB_H
#define RELIEFNT_LINUX_SLAB_H
#include <linux/gfp_types.h>
#include <reliefnt/heap.h>
#define ZERO_SIZE_PTR ((void *)16)
void *__kvmalloc_node_noprof(size_t size, gfp_t flags, int node);
void kvfree(const void *addr);
#define kvmalloc_node(size, flags, node) __kvmalloc_node_noprof(size, flags, node)
#define kvmalloc(size, flags) kvmalloc_node(size, flags, -1)
#define kvzalloc(size, flags) kvmalloc(size, (flags) | __GFP_ZERO)
static inline void *kvmalloc_array(size_t n, size_t size, gfp_t flags)
{
    if (size && n > SIZE_MAX / size) return NULL;
    return kvmalloc(n * size, flags);
}
static inline void *kvcalloc(size_t n, size_t size, gfp_t flags)
{
    return kvmalloc_array(n, size, flags | __GFP_ZERO);
}
#define ZERO_OR_NULL_PTR(p) ((uintptr_t)(p) <= (uintptr_t)ZERO_SIZE_PTR)

/* Single-zone, non-sleeping heap. Account process-owned buffers on request.
 * Native allocations are already cleared, including the non-__GFP_ZERO case. */
static inline void *kmalloc(size_t size, gfp_t flags)
{
    if (!size)
        return ZERO_SIZE_PTR;
    return flags & __GFP_ACCOUNT ? kernel_malloc_accounted(size) : kernel_malloc(size);
}
static inline void *kzalloc(size_t size, gfp_t flags)
{
    void *ptr = kmalloc(size, flags | __GFP_ZERO);
    if (ptr && size)
        __builtin_memset(ptr, 0, size);
    return ptr;
}
static inline void *kmalloc_array(size_t n, size_t size, gfp_t flags)
{
    if (size && n > SIZE_MAX / size)
        return NULL;
    return kmalloc(n * size, flags);
}
static inline void *kcalloc(size_t n, size_t size, gfp_t flags)
{
    if (size && n > SIZE_MAX / size)
        return NULL;
    return kzalloc(n * size, flags);
}
static inline void *kmemdup(const void *src, size_t n, gfp_t flags)
{
    void *copy = kmalloc(n, flags);
    if (copy && n)
        __builtin_memcpy(copy, src, n);
    return copy;
}
static inline void kfree(const void *ptr)
{
    if (!ZERO_OR_NULL_PTR(ptr))
        kernel_free((void *)ptr);
}
#endif
