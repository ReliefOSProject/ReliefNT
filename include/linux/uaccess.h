/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_UACCESS_H
#define RELIEFNT_LINUX_UACCESS_H
#include <linux/types.h>
#include <linux/errno.h>
#include <reliefnt/paging.h>
static inline bool access_ok(const void __user *address, unsigned long size)
{
    uintptr_t start = (uintptr_t)address;
    return start < RELIEFNT_USER_TOP && size <= RELIEFNT_USER_TOP - start;
}
unsigned long copy_from_user(void *to, const void __user *from, unsigned long n);
unsigned long copy_to_user(void __user *to, const void *from, unsigned long n);
unsigned long clear_user(void __user *to, unsigned long n);
#define get_user(x, ptr) ({ \
    __typeof__(*(ptr)) __gu_value; \
    int __gu_rc = copy_from_user((void *)&__gu_value, (ptr), sizeof(__gu_value)) ? -EFAULT : 0; \
    (x) = __gu_rc ? 0 : __gu_value; \
    __gu_rc; \
})
#define put_user(x, ptr) ({ \
    __typeof__(*(ptr)) __pu_value = (x); \
    copy_to_user((ptr), &__pu_value, sizeof(__pu_value)) ? -EFAULT : 0; \
})
#endif
