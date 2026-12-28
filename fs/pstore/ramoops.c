/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/kmsg.h>
#include <reliefnt/mm.h>
#include <reliefnt/time.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <linux/time.h>

#define RAMOOPS_SIGNATURE 0x43474244u
#define RAMOOPS_MIN_RECORD 4096u
#define RAMOOPS_MAX_RECORD (256u * 1024u)
#define PANIC_REPORT_SPACE 3072u

/* Linux persistent_ram_buffer layout for a dmesg zone without ECC. */
struct ramoops_zone {
    uint32_t signature;
    uint32_t start;
    uint32_t size;
    char data[];
};

_Static_assert(sizeof(struct ramoops_zone) == 12, "ramoops header layout");

struct ramoops_record ramoops_records[RAMOOPS_MAX_RECORDS];
uint32_t ramoops_count;
static char *storage;
static uint32_t stride;
static uint32_t cache_line_size;
static struct ramoops_zone *panic_zone;
static size_t panic_length;

/** @brief Read an unsigned decimal or hexadecimal boot parameter with bounds. */
static bool parse_number(const char *text, size_t length, uint64_t *result)
{
    unsigned base = 10;
    if (length > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text += 2;
        length -= 2;
        base = 16;
    }
    if (!length) return false;
    uint64_t value = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned ch = (unsigned char)text[i];
        unsigned digit;
        if (ch >= '0' && ch <= '9') digit = ch - '0';
        else if (ch >= 'a' && ch <= 'f') digit = 10u + ch - 'a';
        else if (ch >= 'A' && ch <= 'F') digit = 10u + ch - 'A';
        else return false;
        if (digit >= base || value > (UINT64_MAX - digit) / base) return false;
        value = value * base + digit;
    }
    *result = value;
    return true;
}

/** @copydoc pstore_configure */
void pstore_configure(const char *cmdline, struct ramoops_config *config)
{
    static const char *const keys[] = {
        "mem_address", "mem_size", "record_size", "console_size",
        "ftrace_size", "pmsg_size", "ecc", "mem_type",
    };
    uint64_t values[sizeof(keys) / sizeof(keys[0])] = {0, 0, RAMOOPS_MIN_RECORD};
    *config = (struct ramoops_config){0};
    bool requested = false, invalid = false;
    for (const char *start = cmdline; start && *start; ) {
        while (*start == ' ' || *start == '\t') ++start;
        const char *end = start;
        while (*end && *end != ' ' && *end != '\t') ++end;
        if (end - start > 8 && !__builtin_memcmp(start, "ramoops.", 8)) {
            const char *key = start + 8;
            for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
                size_t n = __builtin_strlen(keys[i]);
                if ((size_t)(end - key) <= n || key[n] != '=' ||
                    __builtin_memcmp(key, keys[i], n)) continue;
                requested |= i < 3;
                if (!parse_number(key + n + 1, end - (key + n + 1), &values[i]))
                    invalid = true;
                break;
            }
        }
        start = end;
    }
    if (!requested) return;
    uint64_t address = values[0], bytes = values[1], record = values[2];
    if (invalid || values[3] || values[4] || values[5] || values[6] ||
        (values[7] && values[7] != 2) || !address ||
        record < RAMOOPS_MIN_RECORD || record > RAMOOPS_MAX_RECORD ||
        (record & (record - 1)) || bytes < record ||
        bytes / record > RAMOOPS_MAX_RECORDS || bytes % record ||
        (address & (RAMOOPS_MIN_RECORD - 1u)) || bytes > UINT64_MAX - address) {
        pr_warn("ramoops: invalid or unsupported persistent RAM geometry\n");
        return;
    }
    config->memory.start = address;
    config->memory.bytes = bytes;
    config->record_size = (uint32_t)record;
}

/** @brief Borrow the fixed on-media zone for a validated slot index. */
static struct ramoops_zone *zone_at(uint32_t index)
{
    return (struct ramoops_zone *)(storage + (size_t)index * stride);
}

/** @brief Make writes reach retained RAM without relying on the reset's cache policy. */
static void persist(const void *bytes, size_t length)
{
    __asm__ volatile("mfence" ::: "memory");
    if (!cache_line_size) {
        __asm__ volatile("wbinvd" ::: "memory");
        return;
    }
    uintptr_t end = (uintptr_t)bytes + length;
    uintptr_t line = (uintptr_t)bytes & ~(uintptr_t)(cache_line_size - 1u);
    for (; line < end; line += cache_line_size)
        __asm__ volatile("clflush (%0)" :: "r"(line) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

/** @brief Decode the validated, bounded uncompressed or compressed Linux kmsg header. */
static bool recover(uint32_t index)
{
    const struct ramoops_zone *zone = zone_at(index);
    uint32_t capacity = stride - sizeof(*zone), size = zone->size, start = zone->start;
    if (zone->signature != RAMOOPS_SIGNATURE || size > capacity || size < 9 ||
        start > size || (size < capacity && start != size)) return false;
    uint32_t first = start == size ? 0 : start;
    char header[36];
    uint32_t length = size < sizeof(header) ? size : sizeof(header);
    for (uint32_t i = 0; i < length; ++i)
        header[i] = zone->data[(first + i) % capacity];
    if (__builtin_memcmp(header, "====", 4)) return false;

    uint32_t pos = 4;
    while (pos < length && header[pos] >= '0' && header[pos] <= '9') ++pos;
    uint64_t seconds, micros;
    if (pos == length || header[pos] != '.' ||
        !parse_number(header + 4, pos - 4, &seconds) || seconds > INT64_MAX) return false;
    uint32_t fraction = ++pos;
    while (pos < length && header[pos] >= '0' && header[pos] <= '9') ++pos;
    if (pos - fraction > 6 || !parse_number(header + fraction, pos - fraction, &micros))
        return false;
    bool compressed = false;
    if (pos + 1 < length && header[pos] == '-') {
        char format = header[pos + 1];
        if (format != 'C' && format != 'D') return false;
        compressed = format == 'C';
        pos += 2;
    }
    if (pos >= length || header[pos++] != '\n' || pos >= size) return false;
    ramoops_records[index] = (struct ramoops_record){
        .seconds = seconds, .microseconds = (uint32_t)micros,
        .offset = (first + pos) % capacity, .length = size - pos,
        .state = RAMOOPS_PRESENT, .compressed = compressed,
    };
    return true;
}

/** @copydoc pstore_init */
void pstore_init(const struct ramoops_config *config)
{
    const struct mm_boot_ram_reservation *memory = &config->memory;
    if (!memory->bytes) return;
    storage = memory->accepted ? mm_phys_to_virt(memory->start) : NULL;
    if (!storage || (uintptr_t)mm_phys_to_virt(memory->start + memory->bytes - 1u) !=
                    (uintptr_t)storage + memory->bytes - 1u) {
        storage = NULL;
        pr_warn("ramoops: requested RAM is unavailable or overlaps a boot reservation\n");
        return;
    }

    uint32_t ax = 1, bx, cx, dx;
    __asm__ volatile("cpuid" : "+a"(ax), "=b"(bx), "=c"(cx), "=d"(dx));
    uint32_t line_size = ((bx >> 8) & 255u) * 8u;
    if ((dx & (1u << 19)) && line_size && !(line_size & (line_size - 1u)))
        cache_line_size = line_size;

    stride = config->record_size;
    ramoops_count = (uint32_t)(memory->bytes / stride);
    unsigned recovered = 0;
    for (uint32_t i = 0; i < ramoops_count; ++i)
        if (recover(i)) ++recovered;
    pr_info("ramoops: using %llu bytes at 0x%llx, recovered %u panic records\n",
            (unsigned long long)memory->bytes, (unsigned long long)memory->start, recovered);
}

/** @copydoc ramoops_read */
void ramoops_read(uint32_t slot, uint32_t offset, void *bytes, uint32_t length)
{
    const struct ramoops_zone *zone = zone_at(slot);
    uint32_t capacity = stride - sizeof(*zone);
    uint32_t first = (ramoops_records[slot].offset + offset) % capacity;
    uint32_t head = length < capacity - first ? length : capacity - first;
    __builtin_memcpy(bytes, zone->data + first, head);
    __builtin_memcpy((char *)bytes + head, zone->data, length - head);
}

/** @copydoc ramoops_erase */
int ramoops_erase(uint32_t slot)
{
    struct ramoops_record *record = &ramoops_records[slot];
    uint32_t expected = RAMOOPS_PRESENT;
    if (!__atomic_compare_exchange_n(&record->state, &expected, RAMOOPS_BUSY, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return -ENOENT;
    struct ramoops_zone *zone = zone_at(slot);
    /* Preserve the contents for any retained file descriptors this boot. */
    zone->signature = 0;
    persist(zone, sizeof(*zone));
    __atomic_store_n(&record->state, RAMOOPS_EMPTY, __ATOMIC_RELEASE);
    return 0;
}

/** @brief Claim a free zone, or replace the oldest recovered dump at capacity. */
static struct ramoops_zone *claim_panic_zone(void)
{
    for (uint32_t attempt = 0; attempt < ramoops_count; ++attempt) {
        uint32_t oldest = RAMOOPS_MAX_RECORDS, expected = RAMOOPS_PRESENT;
        for (uint32_t i = 0; i < ramoops_count; ++i) {
            const struct ramoops_record *record = &ramoops_records[i];
            uint32_t state = __atomic_load_n(&record->state, __ATOMIC_ACQUIRE);
            if (state == RAMOOPS_EMPTY) {
                oldest = i;
                expected = state;
                break;
            }
            if (state != RAMOOPS_PRESENT) continue;
            if (oldest == RAMOOPS_MAX_RECORDS ||
                record->seconds < ramoops_records[oldest].seconds ||
                (record->seconds == ramoops_records[oldest].seconds &&
                 record->microseconds < ramoops_records[oldest].microseconds))
                oldest = i;
        }
        if (oldest == RAMOOPS_MAX_RECORDS) return NULL;
        if (__atomic_compare_exchange_n(&ramoops_records[oldest].state, &expected,
                                         RAMOOPS_BUSY, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
            return zone_at(oldest);
    }
    return NULL;
}

/** @brief Emit a decimal header field, including leading zeroes for microseconds. */
static char *write_decimal(char *out, uint64_t value, unsigned width)
{
    char digits[20];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value || count < width);
    while (count) *out++ = digits[--count];
    return out;
}

/** @copydoc pstore_panic_begin */
void pstore_panic_begin(void)
{
    panic_zone = claim_panic_zone();
    if (!panic_zone) return;
    panic_zone->signature = 0;
    persist(panic_zone, sizeof(*panic_zone));

    struct linux_timespec time = {0};
    time_panic_realtime(&time);
    char *begin = panic_zone->data;
    __builtin_memcpy(begin, "====", 4);
    char *header = write_decimal(begin + 4, (uint64_t)time.tv_sec, 1);
    *header++ = '.';
    header = write_decimal(header, (uint64_t)time.tv_nsec / 1000u, 6);
    static const char suffix[] = "-D\nPanic#1 Part1\n";
    __builtin_memcpy(header, suffix, sizeof(suffix) - 1u);
    panic_length = (size_t)(header - begin) + sizeof(suffix) - 1u;
    size_t history_space = stride - sizeof(*panic_zone) - panic_length - PANIC_REPORT_SPACE;
    panic_length += printk_panic_snapshot(begin + panic_length, history_space);
}

/** @copydoc pstore_panic_line */
void pstore_panic_line(const char *line, size_t length)
{
    if (!panic_zone || length > stride - sizeof(*panic_zone) - panic_length) return;
    __builtin_memcpy(panic_zone->data + panic_length, line, length);
    panic_length += length;
}

/** @copydoc pstore_panic_commit */
void pstore_panic_commit(void)
{
    if (!panic_zone) return;
    panic_zone->start = (uint32_t)panic_length % (stride - sizeof(*panic_zone));
    panic_zone->size = (uint32_t)panic_length;
    persist(panic_zone, sizeof(*panic_zone) + panic_length);
    panic_zone->signature = RAMOOPS_SIGNATURE;
    persist(panic_zone, sizeof(*panic_zone));
    panic_zone = NULL;
}
