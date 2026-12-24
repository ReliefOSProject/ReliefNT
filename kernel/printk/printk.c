/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/printk.h>
#include <reliefnt/console.h>
#include <reliefnt/export.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/time.h>
#include <stdarg.h>

struct log_format {
    char *data;
    size_t length;
    size_t capacity;
    bool truncated;
};

struct format_spec {
    int width;
    int precision;
    bool left;
    bool zero;
    bool alternate;
    char sign;
};

/** @brief Append one byte or flag truncation when the record is full. */
static void format_char(struct log_format *output, char ch)
{
    if (output->length == output->capacity) output->truncated = true;
    else output->data[output->length++] = ch;
}

/** @brief Append bounded padding without continuing after truncation. */
static void format_pad(struct log_format *output, int count, char ch)
{
    while (count-- > 0 && !output->truncated) format_char(output, ch);
}

/** @brief Append a text field using byte precision and alignment. */
static void format_text(struct log_format *output, const char *text, int length,
                        const struct format_spec *spec)
{
    int padding = spec->width - length;
    if (!spec->left) format_pad(output, padding, ' ');
    for (int i = 0; i < length && !output->truncated; ++i) format_char(output, text[i]);
    if (spec->left) format_pad(output, padding, ' ');
}

/** @brief Render a signed or unsigned integer with bounded field sizing. */
static void format_number(struct log_format *output, uint64_t value, unsigned base,
                          bool upper, char sign, const struct format_spec *spec)
{
    char buffer[24];
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    bool hex_prefix = spec->alternate && base == 16 && value;
    int count = 0;
    if (value || spec->precision != 0) {
        do {
            buffer[count++] = digits[value % base];
            value /= base;
        } while (value);
    }
    int zeroes = spec->precision > count ? spec->precision - count : 0;
    if (spec->alternate && base == 8 && !zeroes && (!count || buffer[count - 1] != '0'))
        ++zeroes;
    int padding = spec->width - count - zeroes - (sign ? 1 : 0) - (hex_prefix ? 2 : 0);
    if (!spec->left) {
        if (spec->zero && spec->precision < 0 && padding > 0) zeroes += padding;
        else format_pad(output, padding, ' ');
    }
    if (sign) format_char(output, sign);
    if (hex_prefix) {
        format_char(output, '0');
        format_char(output, upper ? 'X' : 'x');
    }
    format_pad(output, zeroes, '0');
    while (count && !output->truncated) format_char(output, buffer[--count]);
    if (spec->left) format_pad(output, padding, ' ');
}

/** @brief Parse a decimal width or precision and consume all its digits. */
static int format_decimal(const char **cursor)
{
    int value = 0;
    while (**cursor >= '0' && **cursor <= '9') {
        value = 10 * value + (*(*cursor)++ - '0');
        if (value > (int)KMSG_MESSAGE_MAX) value = KMSG_MESSAGE_MAX;
    }
    return value;
}

enum format_length { FMT_INT, FMT_HH, FMT_H, FMT_L, FMT_LL, FMT_Z, FMT_T, FMT_J };

/** @brief Read the integer type modifier following a conversion width. */
static enum format_length format_length(const char **cursor)
{
    switch (**cursor) {
    case 'h':
        ++*cursor;
        if (**cursor == 'h') { ++*cursor; return FMT_HH; }
        return FMT_H;
    case 'l':
        ++*cursor;
        if (**cursor == 'l') { ++*cursor; return FMT_LL; }
        return FMT_L;
    case 'z': ++*cursor; return FMT_Z;
    case 't': ++*cursor; return FMT_T;
    case 'j': ++*cursor; return FMT_J;
    default: return FMT_INT;
    }
}

/** @brief Format kernel integer, string, character and pointer conversions.
 * Unsupported conversions terminate formatting without consuming a value of
 * unknown type. Kernel formatting does not use floating-point or writes.
 */
static void format_message(struct log_format *output, const char *fmt, va_list arguments)
{
    for (const char *p = fmt; *p && !output->truncated;) {
        if (*p != '%') {
            format_char(output, *p++);
            continue;
        }
        const char *start = p++;
        struct format_spec spec = {.precision = -1};
        for (;; ++p) {
            if (*p == '-') spec.left = true;
            else if (*p == '0') spec.zero = true;
            else if (*p == '#') spec.alternate = true;
            else if (*p == '+' || (*p == ' ' && !spec.sign)) spec.sign = *p;
            else if (*p != ' ') break;
        }
        if (*p == '*') {
            int width = va_arg(arguments, int);
            ++p;
            if (width < 0) spec.left = true;
            if (width > (int)KMSG_MESSAGE_MAX || width < -(int)KMSG_MESSAGE_MAX)
                spec.width = KMSG_MESSAGE_MAX;
            else spec.width = width < 0 ? -width : width;
        } else {
            spec.width = format_decimal(&p);
        }
        if (*p == '.') {
            ++p;
            if (*p == '*') {
                ++p;
                spec.precision = va_arg(arguments, int);
            } else {
                spec.precision = format_decimal(&p);
            }
            if (spec.precision > (int)KMSG_MESSAGE_MAX) spec.precision = KMSG_MESSAGE_MAX;
        }
        enum format_length length = format_length(&p);
        if (!*p) {
            format_text(output, start, (int)(p - start), &(struct format_spec){0});
            break;
        }
        char conversion = *p++;
        switch (conversion) {
        case 's': {
            const char *text = va_arg(arguments, const char *);
            if (!text) text = "(null)";
            int limit = spec.precision < 0 ? (int)KMSG_MESSAGE_MAX + 1 : spec.precision;
            int len = 0;
            while (len < limit && text[len]) ++len;
            format_text(output, text, len, &spec);
            break;
        }
        case 'c': {
            char ch = (char)va_arg(arguments, int);
            format_text(output, &ch, 1, &spec);
            break;
        }
        case 'd':
        case 'i': {
            int64_t value;
            switch (length) {
            case FMT_HH: value = (signed char)va_arg(arguments, int); break;
            case FMT_H: value = (short)va_arg(arguments, int); break;
            case FMT_L: value = va_arg(arguments, long); break;
            case FMT_LL: value = va_arg(arguments, long long); break;
            case FMT_Z:
            case FMT_T: value = va_arg(arguments, ptrdiff_t); break;
            case FMT_J: value = va_arg(arguments, intmax_t); break;
            default: value = va_arg(arguments, int); break;
            }
            format_number(output, value < 0 ? -(uint64_t)value : (uint64_t)value, 10,
                          false, value < 0 ? '-' : spec.sign, &spec);
            break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            uint64_t value;
            switch (length) {
            case FMT_HH: value = (unsigned char)va_arg(arguments, unsigned); break;
            case FMT_H: value = (unsigned short)va_arg(arguments, unsigned); break;
            case FMT_L: value = va_arg(arguments, unsigned long); break;
            case FMT_LL: value = va_arg(arguments, unsigned long long); break;
            case FMT_Z:
            case FMT_T: value = va_arg(arguments, size_t); break;
            case FMT_J: value = va_arg(arguments, uintmax_t); break;
            default: value = va_arg(arguments, unsigned); break;
            }
            unsigned base = conversion == 'u' ? 10 : conversion == 'o' ? 8 : 16;
            format_number(output, value, base, conversion == 'X', 0, &spec);
            break;
        }
        case 'p': {
            uintptr_t value = (uintptr_t)va_arg(arguments, void *);
            if (*p == 'x') {
                ++p;
                if (!spec.width) spec.width = 2 * sizeof(value);
                spec.zero = true;
                format_number(output, value, 16, false, 0, &spec);
            } else {
                const char *text = value ? "(ptrval)" : "(null)";
                format_text(output, text, (int)__builtin_strlen(text), &spec);
            }
            break;
        }
        case '%':
            format_char(output, '%');
            break;
        default: {
            static const char unsupported[] = "[unsupported format]";
            format_text(output, unsupported, sizeof(unsupported) - 1, &spec);
            goto done;
        }
        }
    }
done:
    if (output->truncated) {
        static const char marker[] = " ... [truncated]";
        size_t length = sizeof(marker) - 1u;
        __builtin_memcpy(output->data + output->length - length, marker, length);
    }
}

/* Native console_log callers and existing modules retain their severity ABI. */
static const unsigned native_levels[] = {
    PRINTK_DEBUG, PRINTK_INFO, PRINTK_WARNING, PRINTK_ERR, PRINTK_EMERG,
};
static const char *const native_level_names[] = {
    "[DEBUG] ", "[INFO] ", "[WARN] ", "[ERROR] ", "[FATAL] ",
};

/** @brief Translate the existing module severity enum into a syslog level. */
static unsigned native_priority(enum console_log_level level)
{
    return (unsigned)level <= CONSOLE_LOG_FATAL ? native_levels[level] : PRINTK_INFO;
}

/** @brief Normalize the first component prefix written by a legacy caller. */
static void normalize_component(struct log_format *message)
{
    char *text = message->data;
    if (message->length < 4 || text[0] != '[') return;
    for (size_t i = 1; i + 1 < message->length && i <= 32; ++i) {
        char ch = text[i];
        if (ch == ']' && i > 1 && text[i + 1] == ' ') {
            text[i] = ':';
            __builtin_memmove(text, text + 1, --message->length);
            return;
        }
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.'))
            return;
    }
}

/** @brief Copy a bounded device identifier, including its terminator. */
static void copy_identifier(char *out, size_t capacity, const char *value)
{
    size_t i = 0;
    for (; value && i + 1 < capacity && value[i]; ++i) out[i] = value[i];
    out[i] = 0;
}

/** @brief Publish formatted kernel text before offering the record to the consoles. */
static int emit_kernel(unsigned priority, unsigned flags, bool legacy,
                       const char *subsystem, const char *device,
                       const char *fmt, va_list args)
{
    if (!fmt || !*fmt) return 0;
    struct printk_record record;
    struct log_format message = {.data = record.text, .capacity = sizeof(record.text)};
    format_message(&message, fmt, args);
    if (legacy) normalize_component(&message);

    size_t accepted = message.length;
    if (message.length && record.text[message.length - 1] == '\n') --message.length;
    record.length = (uint16_t)message.length;
    record.priority = priority;
    record.flags = flags;
    record.timestamp = priority == PRINTK_EMERG
        ? time_ticks() * (1000000u / RELIEFNT_TICK_HZ) : time_uptime_us();
    copy_identifier(record.subsystem, sizeof(record.subsystem), subsystem);
    copy_identifier(record.device, sizeof(record.device), device);
    if (priority == PRINTK_EMERG) {
        /* Do not wait on a lock interrupted by a fatal exception. */
        record.flags |= PRINTK_DIRECT;
        console_log_emergency(&record);
        if (!printk_store_emergency(&record)) return (int)accepted;
    } else {
        printk_store(&record);
    }
    (void)console_log_flush();
    return (int)accepted;
}

/** @copydoc printk */
int printk(const char *fmt, ...)
{
    if (!fmt) return 0;
    unsigned priority = printk_default_message_level();
    unsigned flags = 0;
    va_list args;
    va_start(args, fmt);
    while (fmt[0] == '\001' && fmt[1]) {
        if (fmt[1] >= '0' && fmt[1] <= '7') priority = fmt[1] - '0';
        else if (fmt[1] == 'c') flags |= PRINTK_CONT;
        else break;
        fmt += 2;
    }
    int written = emit_kernel(priority, flags, false, NULL, NULL, fmt, args);
    va_end(args);
    return written;
}
EXPORT_SYMBOL(printk);

/** @copydoc printk_device */
int printk_device(unsigned level, const char *subsystem, const char *device,
                  const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int written = emit_kernel(level & 7u, 0, false, subsystem, device, fmt, args);
    va_end(args);
    return written;
}
EXPORT_SYMBOL(printk_device);

/** @copydoc console_log_enabled */
bool console_log_enabled(enum console_log_level level)
{
    return console_log_would_show(native_priority(level));
}

/** @copydoc console_log */
void console_log(enum console_log_level level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    emit_kernel(native_priority(level), 0, true, NULL, NULL, fmt, args);
    va_end(args);
}
EXPORT_SYMBOL(console_log);

/** @copydoc console_printf */
void console_printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    emit_kernel(PRINTK_INFO, 0, true, NULL, NULL, fmt, args);
    va_end(args);
}

/** @copydoc console_log_write */
void console_log_write(const char *text)
{
    if (!text) return;
    for (unsigned level = CONSOLE_LOG_DEBUG; level <= CONSOLE_LOG_FATAL; ++level) {
        size_t length = __builtin_strlen(native_level_names[level]);
        if (!__builtin_strncmp(text, native_level_names[level], length)) {
            console_log((enum console_log_level)level, "%s", text + length);
            return;
        }
    }
    console_log(CONSOLE_LOG_INFO, "%s", text);
}

/** @copydoc printk_panic_record */
void printk_panic_record(const char *text, size_t length)
{
    if (!length || (length == 1 && text[0] == '\n')) return;
    struct printk_record record = {.priority = PRINTK_EMERG,
        .timestamp = time_ticks() * (1000000u / RELIEFNT_TICK_HZ)};
    if (length > sizeof(record.text)) length = sizeof(record.text);
    if (text[length - 1] == '\n') --length;
    record.length = (uint16_t)length;
    __builtin_memcpy(record.text, text, length);
    (void)printk_store_emergency(&record);
}
