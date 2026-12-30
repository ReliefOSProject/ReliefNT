/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_UACCESS_H
#define RELIEFNT_LINUX_UACCESS_H
#include <linux/types.h>
#include <linux/errno.h>
#include <reliefnt/paging.h>
#define u64_to_user_ptr(x) ((void __user *)(uintptr_t)(x))
static inline bool access_ok(const void __user *address, unsigned long size)
{
    uintptr_t start = (uintptr_t)address;
    return start < RELIEFNT_USER_TOP && size <= RELIEFNT_USER_TOP - start;
}
unsigned long copy_from_user(void *to, const void __user *from, unsigned long n);
unsigned long copy_to_user(void __user *to, const void *from, unsigned long n);
/** @brief Return bytes before NUL, count on truncation, or -EFAULT. */
long strncpy_from_user(char *dst, const char __user *src, long count);
unsigned long clear_user(void __user *to, unsigned long n);

/** @brief Copy a size-versioned UAPI object, checking unknown tail bytes for zero. */
static inline int copy_struct_from_user(void *dst, size_t ksize, const void __user *src, size_t usize)
{
    if (ksize > usize) __builtin_memset((char *)dst + usize, 0, ksize - usize);
    for (size_t pos = ksize; pos < usize;) {
        unsigned char tmp[64];
        size_t n = usize - pos < sizeof(tmp) ? usize - pos : sizeof(tmp);
        if (copy_from_user(tmp, (const char __user *)src + pos, n)) return -EFAULT;
        for (size_t i = 0; i < n; ++i) if (tmp[i]) return -E2BIG;
        pos += n;
    }
    return copy_from_user(dst, src, usize < ksize ? usize : ksize) ? -EFAULT : 0;
}
#define get_user(x, ptr) ({ \
    __auto_type __gu_value = (__typeof__(*(ptr)))0; \
    int __gu_rc = copy_from_user((void *)&__gu_value, (ptr), sizeof(__gu_value)) ? -EFAULT : 0; \
    (x) = __gu_rc ? 0 : __gu_value; \
    __gu_rc; \
})
#define put_user(x, ptr) ({ \
    __typeof__(*(ptr)) __pu_value = (x); \
    copy_to_user((ptr), &__pu_value, sizeof(__pu_value)) ? -EFAULT : 0; \
})
#endif
