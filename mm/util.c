/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/string.h>

char *kmemdup_nul(const char *src, size_t len, gfp_t gfp)
{
    if (!src || len == SIZE_MAX) return NULL;
    char *copy = kmalloc(len + 1, gfp);
    if (!copy) return NULL;
    memcpy(copy, src, len);
    copy[len] = '\0';
    return copy;
}
EXPORT_SYMBOL(kmemdup_nul);

char *kstrndup(const char *src, size_t max, gfp_t gfp)
{
    return src ? kmemdup_nul(src, strnlen(src, max), gfp) : NULL;
}
EXPORT_SYMBOL(kstrndup);

char *kstrdup(const char *src, gfp_t gfp)
{
    return src ? kmemdup(src, strlen(src) + 1, gfp) : NULL;
}
EXPORT_SYMBOL(kstrdup);

static void *user_memdup(const void __user *src, size_t len, bool nul)
{
    if (nul && len == SIZE_MAX) return ERR_PTR(-ENOMEM);
    u8 *copy = kmalloc(len + nul, GFP_KERNEL);
    if (!copy) return ERR_PTR(-ENOMEM);
    if (len && copy_from_user(copy, src, len)) {
        kfree(copy);
        return ERR_PTR(-EFAULT);
    }
    if (nul) copy[len] = 0;
    return copy;
}

void *memdup_user(const void __user *src, size_t len)
{
    return user_memdup(src, len, false);
}
EXPORT_SYMBOL(memdup_user);

void *memdup_user_nul(const void __user *src, size_t len)
{
    return user_memdup(src, len, true);
}
EXPORT_SYMBOL(memdup_user_nul);
