/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <reliefnt/console.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/time.h>
#include <reliefnt/wait.h>
#include <linux/errno.h>
#include <linux/poll.h>

DECLARE_WAIT_QUEUE_HEAD(log_wait);

#define KMSG_RECORDS 512u

struct kmsg_record {
    uint64_t timestamp;
    uint16_t length;
    uint16_t priority;
    char text[KMSG_MESSAGE_MAX];
};

static struct kmsg_record records[KMSG_RECORDS];
static DEFINE_RAW_SPINLOCK(ring_lock);
static uint64_t next_sequence;
static uint64_t notified_sequence;

/** @brief Compute the oldest live record from a single sequence snapshot. */
static uint64_t oldest(uint64_t next)
{
    return next > KMSG_RECORDS ? next - KMSG_RECORDS : 0;
}

/** @copydoc kmsg_append */
void kmsg_append(unsigned priority, uint64_t timestamp, const char *text, size_t length)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&ring_lock, flags);
    uint64_t next = __atomic_load_n(&next_sequence, __ATOMIC_RELAXED);
    struct kmsg_record *record = &records[next % KMSG_RECORDS];
    if (next && timestamp < records[(next - 1) % KMSG_RECORDS].timestamp)
        timestamp = records[(next - 1) % KMSG_RECORDS].timestamp;
    if (length > sizeof(record->text)) length = sizeof(record->text);
    record->timestamp = timestamp;
    record->length = (uint16_t)length;
    record->priority = (uint16_t)priority;
    __builtin_memcpy(record->text, text, length);
    __atomic_store_n(&next_sequence, next + 1, __ATOMIC_RELEASE);
    raw_spin_unlock_irqrestore(&ring_lock, flags);
}

/** @copydoc kmsg_next_sequence */
uint64_t kmsg_next_sequence(void)
{
    return __atomic_load_n(&next_sequence, __ATOMIC_ACQUIRE);
}

/** @copydoc kmsg_first_sequence */
uint64_t kmsg_first_sequence(void)
{
    return oldest(kmsg_next_sequence());
}

/** @copydoc kmsg_readiness */
short kmsg_readiness(uint64_t sequence)
{
    uint64_t next = kmsg_next_sequence();
    if (sequence >= next) return 0;
    return POLLIN | POLLRDNORM | (sequence < oldest(next) ? POLLERR | POLLPRI : 0);
}

/** @brief Write a decimal field and its separator into the bounded header.
 * @param cursor Next output byte, with room for a uint64_t and a comma.
 * @param value Field value. @return Position immediately after the comma.
 */
static char *decimal_field(char *cursor, uint64_t value)
{
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (count) *cursor++ = digits[--count];
    *cursor++ = ',';
    return cursor;
}

/** @brief Determine whether the kmsg record format escapes this byte. */
static bool escape_byte(unsigned char ch)
{
    return ch < 32 || ch >= 127 || ch == '\\';
}

/** @copydoc kmsg_read_record */
int kmsg_read_record(uint64_t *sequence, char *buffer, size_t capacity)
{
    uint64_t flags, cursor = *sequence;
    struct kmsg_record record;
    raw_spin_lock_irqsave(&ring_lock, flags);
    uint64_t next = __atomic_load_n(&next_sequence, __ATOMIC_RELAXED);
    uint64_t first = oldest(next);
    if (cursor < first) {
        *sequence = first;
        raw_spin_unlock_irqrestore(&ring_lock, flags);
        return -EPIPE;
    }
    if (cursor >= next) {
        raw_spin_unlock_irqrestore(&ring_lock, flags);
        return -EAGAIN;
    }
    record = records[cursor % KMSG_RECORDS];
    *sequence = cursor + 1;
    raw_spin_unlock_irqrestore(&ring_lock, flags);

    char header[64];
    char *end = decimal_field(header, record.priority);
    end = decimal_field(end, cursor);
    end = decimal_field(end, record.timestamp);
    *end++ = '-';
    *end++ = ';';
    size_t header_length = (size_t)(end - header);
    size_t length = header_length + 1; /* Final newline. */
    for (size_t i = 0; i < record.length; ++i)
        length += escape_byte((unsigned char)record.text[i]) ? 4u : 1u;
    if (length > capacity) return -EINVAL;
    __builtin_memcpy(buffer, header, header_length);
    end = buffer + header_length;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < record.length; ++i) {
        unsigned char ch = (unsigned char)record.text[i];
        if (escape_byte(ch)) {
            *end++ = '\\';
            *end++ = 'x';
            *end++ = hex[ch >> 4];
            *end++ = hex[ch & 15u];
        } else {
            *end++ = (char)ch;
        }
    }
    *end = '\n';
    return (int)length;
}

/** @copydoc kmsg_write_record */
int kmsg_write_record(const char *buffer, size_t length)
{
    if (length > KMSG_MESSAGE_MAX) return -EINVAL;
    if (!length) return 0;
    char text[KMSG_MESSAGE_MAX];
    __builtin_memcpy(text, buffer, length);
    size_t end = 0, start = 0;
    while (end < length && text[end]) ++end;
    uint32_t priority = 12; /* LOG_USER | LOG_WARNING. */
    if (end > 1 && text[0] == '<') {
        size_t i = 1;
        uint32_t prefix = 0;
        while (i < end && text[i] >= '0' && text[i] <= '9')
            prefix = prefix * 10u + (unsigned)(text[i++] - '0');
        if (i < end && text[i] == '>') {
            priority = prefix & 0x7ffu;
            if (!(priority >> 3)) priority |= 8u;
            start = i + 1;
        }
    }
    if (end > start && text[end - 1] == '\n') --end;
    kmsg_append(priority, time_uptime_us(), text + start, end - start);
    if ((priority & 7u) != 7u) console_write_len(text + start, end - start);
    return (int)length;
}

/** @copydoc kmsg_notify_readers */
void kmsg_notify_readers(void)
{
    uint64_t next = kmsg_next_sequence();
    if (next != notified_sequence) {
        notified_sequence = next;
        wake_up_interruptible_poll(&log_wait, POLLIN | POLLRDNORM);
        kernel_poll_readiness_notify();
    }
}
