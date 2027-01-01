/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/kmsg.h>
#include <linux/irqflags.h>
#include <linux/errno.h>

#define CONSOLE_DRAIN_RECORDS 64u

static bool log_screen = true, log_serial = true, log_color, syslog_console;
static bool log_head_fragment;
static uint32_t console_drain_busy;
static uint64_t console_sequence;

/* This is the visible terminal's replay cache. It retains already rendered,
 * filtered bytes, while the printk ring remains the canonical log. */
static void log_store_bytes(const char *text, size_t length)
{
    size_t added = log_len + length;
    if (added > CONSOLE_LOG_CAP) {
        size_t keep = (log_start + added - CONSOLE_LOG_CAP) % CONSOLE_LOG_CAP;
        log_head_fragment = log_buffer[(keep + CONSOLE_LOG_CAP - 1u) % CONSOLE_LOG_CAP] != '\n';
    }
    size_t end = (log_start + log_len) % CONSOLE_LOG_CAP;
    size_t first = CONSOLE_LOG_CAP - end;
    if (first > length) first = length;
    __builtin_memcpy(log_buffer + end, text, first);
    __builtin_memcpy(log_buffer, text + first, length - first);
    if (added > CONSOLE_LOG_CAP) {
        log_start = (log_start + added - CONSOLE_LOG_CAP) % CONSOLE_LOG_CAP;
        added = CONSOLE_LOG_CAP;
    }
    log_len = added;
}

void log_store(char ch)
{
    log_store_bytes(&ch, 1);
}

size_t console_log_replay_start(void)
{
    size_t first = 0;
    if (!log_screen) return log_len;
    if (log_len == CONSOLE_LOG_CAP && log_head_fragment) {
        while (first < log_len && log_buffer[(log_start + first) % CONSOLE_LOG_CAP] != '\n') ++first;
        if (first < log_len) ++first;
    }
    return first;
}

/** @brief Compare one bounded boot-argument token. */
static bool console_token(const char *token, size_t length, const char *value)
{
    return length == __builtin_strlen(value) && !__builtin_memcmp(token, value, length);
}

/** @copydoc console_log_configure */
void console_log_configure(const char *cmdline)
{
    printk_configure(cmdline);
    log_color = syslog_console = false;
    bool screen = false, serial = false, selected = false, disabled = false, legacy = false;
    log_screen = log_serial = true;
    while (cmdline && *cmdline) {
        while (*cmdline && (unsigned char)*cmdline <= ' ') ++cmdline;
        const char *start = cmdline;
        while ((unsigned char)*cmdline > ' ') ++cmdline;
        size_t length = (size_t)(cmdline - start);
        if (console_token(start, length, "--")) break;
        if (console_token(start, length, "console_msg_format=syslog")) syslog_console = true;
        else if (console_token(start, length, "console_msg_format=default")) syslog_console = false;
        else if (console_token(start, length, "logcolor=1")) log_color = true;
        else if (console_token(start, length, "logcolor=0")) log_color = false;
        else if (console_token(start, length, "log=screen")) {
            legacy = log_screen = true;
            log_serial = false;
        } else if (console_token(start, length, "log=serial")) {
            legacy = log_serial = true;
            log_screen = false;
        } else if (console_token(start, length, "log=none")) {
            legacy = true;
            log_screen = log_serial = false;
        } else if (console_token(start, length, "log=screen,serial") ||
                   console_token(start, length, "log=serial,screen")) {
            legacy = log_screen = log_serial = true;
        } else if (length >= 8 && !__builtin_memcmp(start, "console=", 8)) {
            const char *name = start + 8;
            size_t size = 0;
            while (size < length - 8 && name[size] != ',') ++size;
            size_t digits = 3;
            if (size > 3 && !__builtin_memcmp(name, "tty", 3)) {
                while (digits < size && name[digits] >= '0' && name[digits] <= '9') ++digits;
                if (digits == size) selected = screen = true;
            }
            if (console_token(name, size, "vga")) selected = screen = true;
            else if (console_token(name, size, "ttyS0")) selected = serial = true;
            else if (!size || console_token(name, size, "null") ||
                     console_token(name, size, "ttynull")) selected = disabled = true;
        }
    }
    if (selected && !legacy) {
        log_screen = screen && !disabled;
        log_serial = serial && !disabled;
    }
}

/** @copydoc console_log_serial_selected */
bool console_log_serial_selected(void)
{
    return log_serial;
}

/** @copydoc console_log_would_show */
bool console_log_would_show(unsigned priority)
{
    return priority == PRINTK_EMERG || ((log_screen || log_serial) &&
                                         printk_console_allowed(priority));
}

/** @brief Print one complete log record using the console or emergency sink. */
static void console_print_record(const struct printk_record *record, bool emergency)
{
    unsigned level = record->priority & 7u;
    char line[PRINTK_CONSOLE_LINE_MAX];
    size_t start = 0;
    do {
        size_t end = start;
        while (end < record->length && record->text[end] != '\n') ++end;
        size_t used = printk_text_prefix(line, record->priority, record->timestamp,
                                         syslog_console, printk_time_enabled());
        bool highlight = log_color && level <= PRINTK_WARNING;
        if (highlight) {
            const char *color = level == PRINTK_WARNING ? "\033[33m" : "\033[31m";
            __builtin_memcpy(line + used, color, 5);
            used += 5;
        }
        for (size_t i = start; i < end; ++i) {
            unsigned char ch = (unsigned char)record->text[i];
            if (ch == '\r' && i + 1 == end) continue;
            line[used++] = (ch < 32 && ch != '\t') || ch == 127 ? '?' : (char)ch;
        }
        if (highlight) {
            __builtin_memcpy(line + used, "\033[0m", 4);
            used += 4;
        }
        line[used++] = '\n';
        if (emergency) {
            printk_console_write_emergency(line, used);
        } else {
            unsigned int targets = 0;
            if (!console_service_logs_only && (log_screen || record->priority == PRINTK_EMERG)) {
                log_store_bytes(line, used);
                targets |= PRINTK_CONSOLE_VT;
            }
            if (log_serial && !(record->flags & PRINTK_DIRECT))
                targets |= PRINTK_CONSOLE_SERIAL;
            printk_console_write(line, used, level <= PRINTK_WARNING, targets);
        }
        start = end + 1;
    } while (start <= record->length);
}

/** @copydoc console_log_emergency */
void console_log_emergency(const struct printk_record *record)
{
    unsigned long flags;
    local_irq_save(flags);
    console_print_record(record, true);
    local_irq_restore(flags);
}

/** @copydoc console_log_flush */
bool console_log_flush(void)
{
    uint64_t target = kmsg_next_sequence();
    if (__atomic_load_n(&console_sequence, __ATOMIC_RELAXED) >= target) return true;
    unsigned long flags;
    local_irq_save(flags);
    uint32_t idle = 0;
    bool held = __atomic_compare_exchange_n(&console_drain_busy, &idle, 1, false,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    if (held) {
        uint64_t sequence = __atomic_load_n(&console_sequence, __ATOMIC_RELAXED);
        for (unsigned i = 0; i < CONSOLE_DRAIN_RECORDS && sequence < target; ++i) {
            struct printk_record record;
            int rc = printk_next_record(&sequence, &record);
            if (rc == -EPIPE) continue;
            if (rc) break;
            if (console_log_would_show(record.priority)) console_print_record(&record, false);
        }
        __atomic_store_n(&console_sequence, sequence, __ATOMIC_RELAXED);
        __atomic_store_n(&console_drain_busy, 0, __ATOMIC_RELEASE);
    }
    local_irq_restore(flags);
    return held;
}
