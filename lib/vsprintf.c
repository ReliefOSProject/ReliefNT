/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/sprintf.h>
#include <linux/ctype.h>
#include <linux/bitops.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/export.h>

struct output {
    char *buf;
    size_t limit, count;
};

struct format {
    int width, precision;
    bool left, pad_zero, alternate, plus, space, upper;
};

static void emit(struct output *out, const char *src, size_t n)
{
    if (out->count < out->limit) {
        size_t avail = out->limit - out->count;
        memcpy(out->buf + out->count, src, n < avail ? n : avail);
    }
    out->count += n;
}

static void pad(struct output *out, char c, int n)
{
    if (n <= 0) return;
    if (out->count < out->limit) {
        size_t avail = out->limit - out->count;
        memset(out->buf + out->count, c, (size_t)n < avail ? (size_t)n : avail);
    }
    out->count += n;
}

static int decimal(const char **fmt)
{
    int n = 0;
    while (**fmt >= '0' && **fmt <= '9') {
        int digit = *(*fmt)++ - '0';
        n = n > (__INT_MAX__ - digit) / 10 ? __INT_MAX__ : n * 10 + digit;
    }
    return n;
}

static void string_field(struct output *out, const char *s, int len, struct format spec)
{
    if (!spec.left) pad(out, ' ', spec.width - len);
    emit(out, s, len);
    if (spec.left) pad(out, ' ', spec.width - len);
}

static void number(struct output *out, u64 value, unsigned int base, char sign, struct format spec)
{
    const char *digits = spec.upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char buf[24], *p = buf + sizeof(buf);
    bool octal = spec.alternate && base == 8 && value;
    bool hex = spec.alternate && base == 16;
    do {
        *--p = digits[value % base];
        value /= base;
    } while (value);
    int n = buf + sizeof(buf) - p;
    int precision = spec.precision > n ? spec.precision : n;
    int prefix = !!sign + octal + 2 * hex;
    int width = spec.width > precision ? spec.width - precision - prefix : 0;
    if (!spec.left && !spec.pad_zero) pad(out, ' ', width);
    if (sign) emit(out, &sign, 1);
    if (hex) emit(out, spec.upper ? "0X" : "0x", 2);
    if (octal) emit(out, "0", 1);
    if (!spec.left && spec.pad_zero) pad(out, '0', width);
    pad(out, '0', precision - n);
    emit(out, p, n);
    if (spec.left) pad(out, ' ', width);
}

static void bitmap_field(struct output *out, const unsigned long *bits, int width, bool list)
{
    bool comma = false;
    if (list) {
        for (int i = 0; i < width; ++i) {
            if (!test_bit(i, bits)) continue;
            int low = i;
            while (i + 1 < width && test_bit(i + 1, bits)) ++i;
            if (comma) emit(out, ",", 1);
            comma = true;
            number(out, low, 10, 0, (struct format){0});
            if (low != i) {
                emit(out, "-", 1);
                number(out, i, 10, 0, (struct format){0});
            }
        }
        return;
    }
    while (width > 0) {
        int first = (width - 1) & ~31;
        u32 chunk = 0;
        for (int i = first; i < width; ++i)
            if (test_bit(i, bits)) chunk |= 1U << (i - first);
        if (comma) emit(out, ",", 1);
        comma = true;
        number(out, chunk, 16, 0, (struct format){ .precision = (width - first + 3) / 4 });
        width = first;
    }
}

static void pointer_field(struct output *out, const char **fmt, const void *ptr, struct format spec)
{
    const char *suffix = *fmt;
    while ((**fmt >= 'a' && **fmt <= 'z') || (**fmt >= 'A' && **fmt <= 'Z') ||
           (**fmt >= '0' && **fmt <= '9')) ++*fmt;
    if (*suffix == 'b' && ptr) {
        bitmap_field(out, ptr, spec.width, suffix[1] == 'l');
    } else if (*suffix == 'x' || *suffix == 'a') {
        uintptr_t value = (uintptr_t)ptr;
        if (*suffix == 'a') {
            if (!ptr) { emit(out, "(null)", 6); return; }
            memcpy(&value, ptr, sizeof(value));
            spec.alternate = true;
        }
        if (!spec.width) {
            spec.width = sizeof(ptr) * 2 + 2 * spec.alternate;
            spec.pad_zero = true;
        }
        number(out, value, 16, 0, spec);
    } else if (ptr && (*suffix == 'M' || *suffix == 'm' || (*suffix == 'I' && suffix[1] == '4'))) {
        const u8 *bytes = ptr;
        bool ipv4 = *suffix == 'I';
        int n = ipv4 ? 4 : 6;
        for (int i = 0; i < n; ++i) {
            if (i && *suffix != 'm') emit(out, ipv4 ? "." : suffix[1] == 'F' ? "-" : ":", 1);
            u8 val = bytes[!ipv4 && suffix[1] == 'R' ? n - i - 1 : i];
            number(out, val, ipv4 ? 10 : 16, 0, (struct format){.width = ipv4 ? 0 : 2, .pad_zero = true});
        }
    } else if (!ptr) {
        string_field(out, "(null)", 6, spec);
    } else {
        /* Do not disclose addresses through an ordinary %p before pointer
         * obfuscation is available. %px is the explicit raw format. */
        if (!spec.width) spec.width = sizeof(ptr) * 2;
        string_field(out, "(ptrval)", 8, spec);
    }
}

/** @brief Format kernel strings and integers into a bounded buffer.
 * @return Byte count excluding the terminator, including any truncated bytes.
 */
int vsnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
    if (size > __INT_MAX__) return 0;
    struct output out = { .buf = buf, .limit = size ? size - 1 : 0 };
    while (*fmt) {
        if (*fmt != '%') {
            const char *start = fmt++;
            while (*fmt && *fmt != '%') ++fmt;
            emit(&out, start, fmt - start);
            continue;
        }
        ++fmt;
        struct format spec = { .precision = -1 };
        while (*fmt) {
            if (*fmt == '-') spec.left = true;
            else if (*fmt == '0') spec.pad_zero = true;
            else if (*fmt == '#') spec.alternate = true;
            else if (*fmt == '+') spec.plus = true;
            else if (*fmt == ' ') spec.space = true;
            else break;
            ++fmt;
        }
        if (*fmt == '*') {
            ++fmt;
            spec.width = va_arg(args, int);
            if (spec.width < 0) {
                spec.left = true;
                spec.width = spec.width < -__INT_MAX__ ? __INT_MAX__ : -spec.width;
            }
        } else spec.width = decimal(&fmt);
        if (*fmt == '.') {
            ++fmt;
            if (*fmt == '*') { ++fmt; spec.precision = va_arg(args, int); }
            else spec.precision = decimal(&fmt);
            if (spec.precision < 0) spec.precision = 0;
        }
        char length = 0;
        if (*fmt == 'h' || *fmt == 'l' || *fmt == 'z' || *fmt == 't' || *fmt == 'L') {
            length = *fmt++;
            if (*fmt == length && (length == 'h' || length == 'l')) {
                ++fmt;
                length = length == 'h' ? 'H' : 'L';
            }
        }
        if (!*fmt) break;
        char type = *fmt++;
        if (type == '%') emit(&out, "%", 1);
        else if (type == 's') {
            const char *s = va_arg(args, const char *);
            if (!s) s = "(null)";
            size_t max = spec.precision < 0 ? __INT_MAX__ : spec.precision;
            string_field(&out, s, strnlen(s, max), spec);
        } else if (type == 'c') {
            char c = va_arg(args, int);
            string_field(&out, &c, 1, spec);
        } else if (type == 'p') {
            pointer_field(&out, &fmt, va_arg(args, void *), spec);
        } else {
            bool is_signed = type == 'd' || type == 'i';
            if (!is_signed && type != 'u' && type != 'o' && type != 'x' && type != 'X') break;
            spec.upper = type == 'X';
            unsigned int base = type == 'o' ? 8 : (type == 'x' || type == 'X') ? 16 : 10;
            u64 value;
            char sign = 0;
            if (is_signed) {
                s64 v;
                if (length == 'L') v = va_arg(args, long long);
                else if (length == 'l' || length == 'z' || length == 't') v = va_arg(args, long);
                else v = va_arg(args, int);
                if (length == 'H') v = (signed char)v;
                if (length == 'h') v = (short)v;
                sign = v < 0 ? '-' : spec.plus ? '+' : spec.space ? ' ' : 0;
                value = v < 0 ? 0 - (u64)v : (u64)v;
            } else {
                if (length == 'L') value = va_arg(args, unsigned long long);
                else if (length == 'l' || length == 'z' || length == 't') value = va_arg(args, unsigned long);
                else value = va_arg(args, unsigned int);
                if (length == 'H') value = (u8)value;
                if (length == 'h') value = (u16)value;
            }
            number(&out, value, base, sign, spec);
        }
    }
    if (size) buf[out.count < out.limit ? out.count : out.limit] = 0;
    return out.count > __INT_MAX__ ? __INT_MAX__ : (int)out.count;
}
EXPORT_SYMBOL(vsnprintf);

int vscnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
    int ret = vsnprintf(buf, size, fmt, args);
    return (size_t)ret < size ? ret : size ? (int)size - 1 : 0;
}
EXPORT_SYMBOL(vscnprintf);

int vsprintf(char *buf, const char *fmt, va_list args)
{
    return vsnprintf(buf, __INT_MAX__, fmt, args);
}
EXPORT_SYMBOL(vsprintf);

int snprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return ret;
}
EXPORT_SYMBOL(snprintf);

int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = vscnprintf(buf, size, fmt, args);
    va_end(args);
    return ret;
}
EXPORT_SYMBOL(scnprintf);

int sprintf(char *buf, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int ret = vsprintf(buf, fmt, args);
    va_end(args);
    return ret;
}
EXPORT_SYMBOL(sprintf);

char *kvasprintf(gfp_t flags, const char *fmt, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    int len = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (len < 0 || len == __INT_MAX__) return NULL;
    char *str = kmalloc((size_t)len + 1, flags);
    if (str) vsnprintf(str, (size_t)len + 1, fmt, args);
    return str;
}
EXPORT_SYMBOL(kvasprintf);

char *kasprintf(gfp_t flags, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    char *result = kvasprintf(flags, fmt, args);
    va_end(args);
    return result;
}
EXPORT_SYMBOL(kasprintf);

static const char *scan_number(const char *s, unsigned int width, unsigned int base,
                               bool sign, unsigned long long *value)
{
    bool negative = sign && *s == '-';
    if (negative) { ++s; --width; }
    if ((!base || base == 16) && width > 2 && *s == '0' &&
        _tolower(s[1]) == 'x' && isxdigit(s[2])) {
        base = 16;
        width -= 2;
        s += 2;
    }
    if (!base) base = *s == '0' ? 8 : 10;
    const char *start = s;
    unsigned long long num = 0;
    while (width && isxdigit(*s)) {
        unsigned int digit = isdigit(*s) ? *s - '0' : _tolower(*s) - 'a' + 10;
        if (digit >= base) break;
        num = num * base + digit;
        ++s;
        --width;
    }
    if (start == s) return NULL;
    *value = negative ? -num : num;
    return s;
}

/** @brief Scan kernel text including bounded character classes and integer widths. */
int vsscanf(const char *buf, const char *fmt, va_list args)
{
    const char *s = buf;
    int fields = 0;
    while (*fmt) {
        if (isspace(*fmt)) {
            while (isspace(*fmt)) ++fmt;
            while (isspace(*s)) ++s;
            continue;
        }
        if (*fmt != '%' || fmt[1] == '%') {
            if (*fmt == '%') ++fmt;
            if (*fmt++ != *s) break;
            ++s;
            continue;
        }
        ++fmt;
        bool skip = *fmt == '*';
        if (skip) ++fmt;
        unsigned int width = 0;
        bool bounded = isdigit(*fmt);
        while (isdigit(*fmt)) {
            if (width > (UINT32_MAX - 9) / 10) return fields;
            width = width * 10 + *fmt++ - '0';
        }
        if (bounded && !width) break;
        char length = 0;
        if (*fmt == 'l' || *fmt == 'h' || *fmt == 'z' || *fmt == 'L') {
            length = *fmt++;
            if ((*fmt == 'l' || *fmt == 'h') && *fmt == length) length = toupper(*fmt++);
        }
        char conversion = *fmt;
        if (!conversion) break;
        ++fmt;
        if (conversion == 'n') {
            if (!skip) *va_arg(args, int *) = s - buf;
            continue;
        }
        if (conversion != 'c' && conversion != '[')
            while (isspace(*s)) ++s;
        if (!*s) break;
        if (!bounded) width = conversion == 'c' ? 1 : UINT32_MAX;
        if (conversion == 'c' || conversion == 's' || conversion == '[') {
            bool set[256] = {false}, invert = false;
            if (conversion == '[') {
                if (!bounded) break;
                if (*fmt == '^') { ++fmt; invert = true; }
                if (*fmt == ']') break;
                while (*fmt && *fmt != ']') set[(unsigned char)*fmt++] = true;
                if (!*fmt) break;
                ++fmt;
            }
            const char *begin = s;
            while (*s && width) {
                if (conversion == 's' && isspace(*s)) break;
                if (conversion == '[' && set[(unsigned char)*s] == invert) break;
                ++s;
                --width;
            }
            if (s == begin) break;
            if (skip) continue;
            char *out = va_arg(args, char *);
            memcpy(out, begin, s - begin);
            if (conversion != 'c') out[s - begin] = 0;
            ++fields;
            continue;
        }
        unsigned int base;
        switch (conversion) {
        case 'x': case 'X': base = 16; break;
        case 'o': base = 8; break;
        case 'u': case 'd': base = 10; break;
        case 'i': base = 0; break;
        default: return fields;
        }
        unsigned long long num;
        bool sign = conversion == 'i' || conversion == 'd';
        s = scan_number(s, width, base, sign, &num);
        if (!s) break;
        if (skip) continue;
#define STORE_NUMBER(type) do { \
        if (sign) *va_arg(args, signed type *) = (signed type)num; \
        else *va_arg(args, unsigned type *) = (unsigned type)num; \
    } while (0)
        switch (length) {
        case 'H': STORE_NUMBER(char); break;
        case 'h': STORE_NUMBER(short); break;
        case 'z':
            if (sign) *va_arg(args, ssize_t *) = (ssize_t)num;
            else *va_arg(args, size_t *) = (size_t)num;
            break;
        case 'l': STORE_NUMBER(long); break;
        case 'L': STORE_NUMBER(long long); break;
        default: STORE_NUMBER(int); break;
        }
#undef STORE_NUMBER
        ++fields;
    }
    return fields;
}
EXPORT_SYMBOL(vsscanf);

int sscanf(const char *buf, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int fields = vsscanf(buf, fmt, args);
    va_end(args);
    return fields;
}
EXPORT_SYMBOL(sscanf);
