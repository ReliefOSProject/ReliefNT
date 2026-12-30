/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/bitmap.h>
#include <linux/bitops.h>
#include <linux/ctype.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/export.h>
#include <linux/errno.h>

/* Kernel masks place the highest partial 32-bit group first. Decode from
 * the least significant end so leading zero groups have a natural meaning. */
int bitmap_parse(const char *buf, unsigned int buflen, unsigned long *dst, int nbits)
{
    if (!buf || !dst || nbits < 0) return -EINVAL;
    bitmap_zero(dst, nbits);
    unsigned int end = 0;
    while (end < buflen && buf[end] && buf[end] != '\n') ++end;
    unsigned long base = 0;
    while (end) {
        while (end && (buf[end - 1] == ',' || isspace(buf[end - 1]))) --end;
        if (!end) break;
        unsigned int digits = 0;
        while (end && isxdigit(buf[end - 1])) {
            unsigned char c = buf[--end];
            if (digits >= 8) return -EOVERFLOW;
            unsigned int val = isdigit(c) ? c - '0' : tolower(c) - 'a' + 10;
            for (unsigned int i = 0; i < 4; ++i) {
                if (!(val & (1U << i))) continue;
                unsigned long bit = base + digits * 4 + i;
                if (bit >= (unsigned int)nbits) return -EOVERFLOW;
                set_bit(bit, dst);
            }
            ++digits;
        }
        if (!digits || (end && buf[end - 1] != ',' && !isspace(buf[end - 1]))) return -EINVAL;
        base += 32;
    }
    return 0;
}
EXPORT_SYMBOL(bitmap_parse);

static int bitmap_number(const char **p, unsigned int nbits, unsigned int *value)
{
    if (**p == 'N' && nbits) {
        *value = nbits - 1;
        ++*p;
        return 0;
    }
    if (!isdigit(**p)) return -EINVAL;
    unsigned int result = 0;
    while (isdigit(**p)) {
        unsigned int digit = *(*p)++ - '0';
        if (result > (UINT32_MAX - digit) / 10) return -EOVERFLOW;
        result = result * 10 + digit;
    }
    *value = result;
    return 0;
}

/** @brief Parse CPU lists including N, all, and A-B:used/group strides. */
int bitmap_parselist(const char *buf, unsigned long *dst, int nbits)
{
    if (!buf || !dst || nbits < 0) return -EINVAL;
    bitmap_zero(dst, nbits);
    const char *p = buf;
    while (*p && *p != '\n') {
        if (*p == ',' || isspace(*p)) { ++p; continue; }
        unsigned int start = 0, end, used = 1, group = 1;
        int rc;
        if (tolower(p[0]) == 'a' && tolower(p[1]) == 'l' && tolower(p[2]) == 'l') {
            p += 3;
            end = nbits - 1;
        } else {
            rc = bitmap_number(&p, nbits, &start);
            if (rc) return rc;
            end = start;
            if (*p == '-') {
                ++p;
                rc = bitmap_number(&p, nbits, &end);
                if (rc) return rc;
            }
        }
        if (*p == ':') {
            ++p;
            rc = bitmap_number(&p, nbits, &used);
            if (rc) return rc;
            if (*p++ != '/') return -EINVAL;
            rc = bitmap_number(&p, nbits, &group);
            if (rc) return rc;
            if (!group || used > group) return -EINVAL;
        }
        if (*p && *p != ',' && !isspace(*p)) return -EINVAL;
        if (start > end) return -EINVAL;
        if (end >= (unsigned int)nbits) return -ERANGE;
        for (unsigned int bit = start; bit <= end; ++bit)
            if ((bit - start) % group < used) set_bit(bit, dst);
    }
    return 0;
}
EXPORT_SYMBOL(bitmap_parselist);

static int bitmap_from_user(const char __user *buf, unsigned int len, unsigned long *dst,
                             int nbits, bool list)
{
    char *str = kvmalloc((size_t)len + 1, GFP_KERNEL);
    if (!str) return -ENOMEM;
    int rc = -EFAULT;
    if (!copy_from_user(str, buf, len)) {
        str[len] = 0;
        rc = list ? bitmap_parselist(str, dst, nbits) : bitmap_parse(str, len, dst, nbits);
    }
    kvfree(str);
    return rc;
}

int bitmap_parse_user(const char __user *buf, unsigned int len, unsigned long *dst, int nbits)
{
    return bitmap_from_user(buf, len, dst, nbits, false);
}
EXPORT_SYMBOL(bitmap_parse_user);

int bitmap_parselist_user(const char __user *buf, unsigned int len, unsigned long *dst, int nbits)
{
    return bitmap_from_user(buf, len, dst, nbits, true);
}
EXPORT_SYMBOL(bitmap_parselist_user);
