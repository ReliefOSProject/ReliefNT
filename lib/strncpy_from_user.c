/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/export.h>
#include <linux/uaccess.h>

long strncpy_from_user(char *dst, const char __user *src, long count)
{
    long copied = 0;
    while (copied < count) {
        char byte;
        if (get_user(byte, src + copied)) return -EFAULT;
        dst[copied] = byte;
        if (!byte) break;
        copied++;
    }
    return copied;
}
EXPORT_SYMBOL(strncpy_from_user);
