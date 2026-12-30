/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/kstrtox.h>
#include <linux/errno.h>
#include <linux/export.h>

static int parse_magnitude(const char *s, unsigned int base, unsigned long long *value)
{
    if (!base) base = *s != '0' ? 10 : s[1] == 'x' || s[1] == 'X' ? 16 : 8;
    if (base < 2 || base > 16) return -EINVAL;
    if (base == 16 && *s == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    const char *start = s;
    unsigned long long n = 0;
    for (; *s; ++s) {
        unsigned int digit = (unsigned char)*s;
        if (digit >= '0' && digit <= '9') digit -= '0';
        else if ((digit | 32) >= 'a' && (digit | 32) <= 'f') digit = (digit | 32) - 'a' + 10;
        else break;
        if (digit >= base) break;
        if (n > (UINT64_MAX - digit) / base) return -ERANGE;
        n = n * base + digit;
    }
    if (s == start || (*s && (*s != '\n' || s[1]))) return -EINVAL;
    *value = n;
    return 0;
}

int kstrtoull(const char *s, unsigned int base, unsigned long long *res)
{
    return parse_magnitude(*s == '+' ? s + 1 : s, base, res);
}
EXPORT_SYMBOL(kstrtoull);

int kstrtoll(const char *s, unsigned int base, long long *res)
{
    unsigned long long v;
    bool neg = *s == '-';
    int rc = parse_magnitude(neg || *s == '+' ? s + 1 : s, base, &v);
    if (rc) return rc;
    if (v > (u64)INT64_MAX + neg) return -ERANGE;
    *res = neg ? (long long)(0ULL - v) : (long long)v;
    return 0;
}
EXPORT_SYMBOL(kstrtoll);

#define DEFINE_PARSE(name, type, wide, func) \
    int name(const char *s, unsigned int base, type *res) \
    { \
        wide n; \
        int rc = func(s, base, &n); \
        if (rc) return rc; \
        if ((wide)(type)n != n) return -ERANGE; \
        *res = (type)n; \
        return 0; \
    } \
    EXPORT_SYMBOL(name)
DEFINE_PARSE(kstrtoul, unsigned long, unsigned long long, kstrtoull);
DEFINE_PARSE(kstrtol, long, long long, kstrtoll);
DEFINE_PARSE(kstrtouint, unsigned int, unsigned long long, kstrtoull);
DEFINE_PARSE(kstrtoint, int, long long, kstrtoll);
DEFINE_PARSE(kstrtou64, u64, unsigned long long, kstrtoull);
DEFINE_PARSE(kstrtos64, s64, long long, kstrtoll);
DEFINE_PARSE(kstrtou16, u16, unsigned long long, kstrtoull);
DEFINE_PARSE(kstrtos16, s16, long long, kstrtoll);
DEFINE_PARSE(kstrtou8, u8, unsigned long long, kstrtoull);
DEFINE_PARSE(kstrtos8, s8, long long, kstrtoll);

int kstrtobool(const char *s, bool *res)
{
    if (!s) return -EINVAL;
    switch (*s) {
    case '1': case 'Y': case 'y': case 'T': case 't': *res = true; return 0;
    case '0': case 'N': case 'n': case 'F': case 'f': *res = false; return 0;
    case 'o': case 'O':
        if (s[1] == 'n' || s[1] == 'N') { *res = true; return 0; }
        if (s[1] == 'f' || s[1] == 'F') { *res = false; return 0; }
    }
    return -EINVAL;
}
EXPORT_SYMBOL(kstrtobool);
