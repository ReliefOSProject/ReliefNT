/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_STRING_H_
#define _LINUX_STRING_H_

#include <linux/types.h>
#include <linux/gfp_types.h>

void *memdup_user(const void __user *src, size_t len);
void *memdup_user_nul(const void __user *src, size_t len);
char *kstrdup(const char *src, gfp_t gfp);
char *kstrndup(const char *src, size_t max, gfp_t gfp);
char *kmemdup_nul(const char *src, size_t len, gfp_t gfp);

void *memset(void *, int, size_t);
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
int memcmp(const void *, const void *, size_t);
void *memchr(const void *, int, size_t);
void *memchr_inv(const void *s, int c, size_t n);
size_t strlen(const char *);
size_t strnlen(const char *, size_t);
bool sysfs_streq(const char *s1, const char *s2);
int strcmp(const char *, const char *);
int strcasecmp(const char *, const char *);
int strncasecmp(const char *, const char *, size_t);
int strncmp(const char *, const char *, size_t);
char *strchr(const char *, int);
char *strchrnul(const char *, int);
char *strrchr(const char *, int);
ssize_t sized_strscpy(char *, const char *, size_t);

static inline void memzero_explicit(void *ptr, size_t len)
{
    memset(ptr, 0, len);
    __asm__ volatile("" : : "r"(ptr) : "memory");
}

static inline ssize_t sized_strscpy_pad(char *dst, const char *src, size_t size)
{
    ssize_t n = sized_strscpy(dst, src, size);
    if (n >= 0 && size > (size_t)n + 1)
        memset(dst + n + 1, 0, size - (size_t)n - 1);
    return n;
}

/* A pointer destination needs an explicit length, arrays supply their own. */
#define __strscpy_capacity(dst) (sizeof(dst) + 0 * sizeof(char[ \
    __builtin_types_compatible_p(__typeof__(dst), __typeof__(&(dst)[0])) ? -1 : 1]))
#define __strscpy_array(dst, src) sized_strscpy(dst, src, __strscpy_capacity(dst))
#define __strscpy_pad_array(dst, src) sized_strscpy_pad(dst, src, __strscpy_capacity(dst))
#define __strscpy_select(dst, src, size, fn, ...) fn
#define strscpy(...) \
    __strscpy_select(__VA_ARGS__, sized_strscpy, __strscpy_array)(__VA_ARGS__)
#define strscpy_pad(...) \
    __strscpy_select(__VA_ARGS__, sized_strscpy_pad, __strscpy_pad_array)(__VA_ARGS__)

#endif
