/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_ERR_H
#define RELIEFNT_LINUX_ERR_H

#include <reliefnt/types.h>

/* Native x86-64 Linux reserves the last 4095 pointer values for -errno. */
#define MAX_ERRNO 4095
#define IS_ERR_VALUE(x) ((uintptr_t)(x) >= (uintptr_t)-MAX_ERRNO)

static inline void *ERR_PTR(long error) { return (void *)(intptr_t)error; }
static inline void *ERR_CAST(const void *ptr) { return (void *)ptr; }
static inline long PTR_ERR(const void *ptr) { return (long)(intptr_t)ptr; }
static inline bool IS_ERR(const void *ptr) { return IS_ERR_VALUE(ptr); }
static inline bool IS_ERR_OR_NULL(const void *ptr) { return !ptr || IS_ERR(ptr); }
static inline int PTR_ERR_OR_ZERO(const void *ptr) { return IS_ERR(ptr) ? (int)PTR_ERR(ptr) : 0; }

#endif
