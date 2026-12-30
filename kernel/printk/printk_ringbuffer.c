/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/console.h>
#include <linux/futex.h>
#include <linux/spinlock.h>
#include <linux/irqflags.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/lock.h>
#include <reliefnt/sched.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/time.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/wait.h>
#include <linux/errno.h>
#include <linux/poll.h>

struct printk_descriptor {
    uint64_t timestamp;
    uint32_t offset;
    uint16_t length;
    uint16_t priority;
    uint16_t lines;
    uint8_t flags;
    uint8_t subsystem_length;
    uint8_t device_length;
};

static char text_ring[PRINTK_BUFFER_SIZE];
static struct printk_descriptor record_slots[PRINTK_DESCRIPTORS];
static DEFINE_RAW_SPINLOCK(ring_lock);
DECLARE_WAIT_QUEUE_HEAD(log_wait);
static uint32_t write_offset, bytes_used;
static uint64_t head_sequence, tail_sequence, last_timestamp;
static uint64_t clear_sequence, notified_sequence;

/* The legacy byte stream alone shares a read cursor across opens. Its cursor
 * is protected by the syscall execution transaction, never by a user copy
 * under ring_lock. */
static uint64_t stream_sequence;
static size_t stream_offset;

/** @brief Copy bytes into the circular text allocation at the current tail. */
static void ring_write(const char *text, uint32_t length)
{
    uint32_t span = PRINTK_BUFFER_SIZE - write_offset;
    if (span > length) span = length;
    __builtin_memcpy(text_ring + write_offset, text, span);
    __builtin_memcpy(text_ring, text + span, length - span);
    write_offset = (write_offset + length) % PRINTK_BUFFER_SIZE;
}

/** @brief Copy one wrapped text span and return the following offset. */
static uint32_t ring_read(uint32_t offset, char *text, uint32_t length)
{
    uint32_t span = PRINTK_BUFFER_SIZE - offset;
    if (span > length) span = length;
    __builtin_memcpy(text, text_ring + offset, span);
    __builtin_memcpy(text + span, text_ring, length - span);
    return (offset + length) % PRINTK_BUFFER_SIZE;
}

/** @brief Return the descriptor for a sequence already validated under ring_lock. */
static struct printk_descriptor *desc_at(uint64_t sequence)
{
    return &record_slots[sequence % PRINTK_DESCRIPTORS];
}

/** @brief Store one record while holding ring_lock and evict only complete records. */
static void store_locked(const struct printk_record *record)
{
    uint8_t subsystem = (uint8_t)__builtin_strlen(record->subsystem);
    uint8_t device = (uint8_t)__builtin_strlen(record->device);
    unsigned bytes = record->length + subsystem + device;
    uint64_t next = __atomic_load_n(&tail_sequence, __ATOMIC_RELAXED);
    while (next - head_sequence == PRINTK_DESCRIPTORS ||
           bytes_used + bytes > PRINTK_BUFFER_SIZE) {
        const struct printk_descriptor *old = desc_at(head_sequence++);
        bytes_used -= old->length + old->subsystem_length + old->device_length;
    }
    uint16_t lines = 1;
    for (size_t i = 0; i < record->length; ++i)
        if (record->text[i] == '\n') ++lines;
    if (record->timestamp > last_timestamp) last_timestamp = record->timestamp;
    *desc_at(next) = (struct printk_descriptor){
        .timestamp = last_timestamp, .offset = write_offset, .length = record->length,
        .priority = record->priority, .lines = lines, .flags = record->flags,
        .subsystem_length = subsystem, .device_length = device,
    };
    ring_write(record->text, record->length);
    ring_write(record->subsystem, subsystem);
    ring_write(record->device, device);
    bytes_used += bytes;
    __atomic_store_n(&tail_sequence, next + 1, __ATOMIC_RELEASE);
}

/** @copydoc printk_store */
void printk_store(const struct printk_record *record)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&ring_lock, flags);
    store_locked(record);
    raw_spin_unlock_irqrestore(&ring_lock, flags);
}

void kmsg_append(unsigned priority, uint64_t timestamp, const char *text, size_t length)
{
    struct printk_record record = { .priority = priority, .timestamp = timestamp };
    if (length > sizeof(record.text)) length = sizeof(record.text);
    record.length = length;
    __builtin_memcpy(record.text, text, length);
    printk_store(&record);
}

/** @copydoc printk_store_emergency */
bool printk_store_emergency(const struct printk_record *record)
{
    unsigned long flags;
    local_irq_save(flags);
    bool held = raw_spin_trylock(&ring_lock);
    if (held) {
        store_locked(record);
        raw_spin_unlock(&ring_lock);
    }
    local_irq_restore(flags);
    return held;
}

/** @copydoc kmsg_next_sequence */
uint64_t kmsg_next_sequence(void)
{
    return __atomic_load_n(&tail_sequence, __ATOMIC_ACQUIRE);
}

/** @copydoc kmsg_first_sequence */
uint64_t kmsg_first_sequence(void)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&ring_lock, flags);
    uint64_t value = head_sequence;
    raw_spin_unlock_irqrestore(&ring_lock, flags);
    return value;
}

/** @copydoc kmsg_clear_sequence */
uint64_t kmsg_clear_sequence(void)
{
    return __atomic_load_n(&clear_sequence, __ATOMIC_ACQUIRE);
}

/** @copydoc kmsg_readiness */
short kmsg_readiness(uint64_t sequence)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&ring_lock, flags);
    short events = sequence >= kmsg_next_sequence() ? 0 : POLLIN | POLLRDNORM;
    if (sequence < head_sequence) events |= POLLERR | POLLPRI;
    raw_spin_unlock_irqrestore(&ring_lock, flags);
    return events;
}

/** @brief Materialize an already validated ring record while holding ring_lock. */
static void load_record_locked(uint64_t sequence, struct printk_record *record)
{
    const struct printk_descriptor *desc = desc_at(sequence);
    record->length = desc->length;
    record->priority = desc->priority;
    record->timestamp = desc->timestamp;
    record->flags = desc->flags;
    uint32_t offset = ring_read(desc->offset, record->text, desc->length);
    offset = ring_read(offset, record->subsystem, desc->subsystem_length);
    ring_read(offset, record->device, desc->device_length);
    record->subsystem[desc->subsystem_length] = 0;
    record->device[desc->device_length] = 0;
}

/** @copydoc printk_next_record */
int printk_next_record(uint64_t *sequence, struct printk_record *record)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&ring_lock, flags);
    int status = 0;
    if (*sequence < head_sequence) {
        *sequence = head_sequence;
        status = -EPIPE;
    } else if (*sequence >= kmsg_next_sequence()) {
        status = -EAGAIN;
    } else {
        load_record_locked((*sequence)++, record);
    }
    raw_spin_unlock_irqrestore(&ring_lock, flags);
    return status;
}

/** @brief Write a bounded unsigned number without a trailing NUL. */
static char *decimal(char *out, uint64_t value, size_t width, char pad)
{
    char digits[20];
    size_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    for (size_t i = count; i < width; ++i) *out++ = pad;
    while (count) *out++ = digits[--count];
    return out;
}

/** @copydoc printk_text_prefix */
size_t printk_text_prefix(char *out, unsigned priority, uint64_t timestamp,
                          bool syslog, bool show_time)
{
    char *end = out;
    if (syslog) {
        *end++ = '<';
        end = decimal(end, priority, 0, ' ');
        *end++ = '>';
    }
    if (show_time) {
        *end++ = '[';
        end = decimal(end, timestamp / 1000000u, 5, ' ');
        *end++ = '.';
        end = decimal(end, timestamp % 1000000u, 6, '0');
        *end++ = ']';
        *end++ = ' ';
    }
    return (size_t)(end - out);
}

/** @brief Linux kmsg escapes every nonprintable byte and the backslash. */
static bool kmsg_escape(unsigned char ch)
{
    return ch < 32 || ch >= 127 || ch == '\\';
}

/** @brief Copy and count an escaped field, never writing past capacity. */
static size_t kmsg_escape_text(char *out, size_t cap, const char *text, size_t length)
{
    static const char hex[] = "0123456789abcdef";
    size_t used = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char byte = (unsigned char)text[i];
        if (kmsg_escape(byte)) {
            if (used + 4 <= cap) {
                out[used] = '\\';
                out[used + 1] = 'x';
                out[used + 2] = hex[byte >> 4];
                out[used + 3] = hex[byte & 15u];
            }
            used += 4;
        } else {
            if (used < cap) out[used] = byte;
            ++used;
        }
    }
    return used;
}

/** @brief Count and optionally emit the escaped metadata lines of a device record. */
static size_t kmsg_device_dict(const struct printk_record *record, char *out, size_t cap)
{
    const char *const keys[] = {" SUBSYSTEM=", " DEVICE="};
    const char *const values[] = {record->subsystem, record->device};
    size_t used = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (!values[i][0]) continue;
        size_t key = __builtin_strlen(keys[i]);
        if (used + key <= cap) __builtin_memcpy(out + used, keys[i], key);
        used += key;
        used += kmsg_escape_text(used < cap ? out + used : NULL, used < cap ? cap - used : 0,
                                  values[i], __builtin_strlen(values[i]));
        if (used < cap) out[used] = '\n';
        ++used;
    }
    return used;
}

/** @copydoc kmsg_read_record */
int kmsg_read_record(uint64_t *sequence, char *buffer, size_t capacity)
{
    struct printk_record record;
    uint64_t cursor = *sequence;
    int rc = printk_next_record(sequence, &record);
    if (rc) return rc;

    char header[64];
    char *end = decimal(header, record.priority, 0, ' ');
    *end++ = ',';
    end = decimal(end, cursor, 0, ' ');
    *end++ = ',';
    end = decimal(end, record.timestamp, 0, ' ');
    *end++ = ',';
    *end++ = record.flags & PRINTK_CONT ? 'c' : '-';
    *end++ = ';';
    size_t prefix = (size_t)(end - header);
    size_t body = kmsg_escape_text(NULL, 0, record.text, record.length);
    size_t dictionary = kmsg_device_dict(&record, NULL, 0);
    size_t total = prefix + body + 1 + dictionary;
    if (total > capacity) return -EINVAL;
    __builtin_memcpy(buffer, header, prefix);
    kmsg_escape_text(buffer + prefix, body, record.text, record.length);
    buffer[prefix + body] = '\n';
    kmsg_device_dict(&record, buffer + prefix + body + 1, dictionary);
    return (int)total;
}

/** @copydoc kmsg_write_record */
int kmsg_write_record(const char *buffer, size_t length, uint64_t *write_limit)
{
    if (length > KMSG_MESSAGE_MAX) return -EINVAL;
    if (!length || !printk_devkmsg_allow(write_limit)) return (int)length;
    struct printk_record record = {.timestamp = time_uptime_us()};
    __builtin_memcpy(record.text, buffer, length);
    size_t end = 0, begin = 0;
    while (end < length && record.text[end]) ++end;
    unsigned facility = 1, level = printk_default_message_level();
    if (end > 1 && record.text[0] == '<') {
        size_t i = 1;
        uint32_t prefix = 0;
        while (i < end && record.text[i] >= '0' && record.text[i] <= '9')
            prefix = prefix * 10u + (unsigned)(record.text[i++] - '0');
        if (i < end && record.text[i] == '>') {
            level = prefix & 7u;
            facility = (prefix >> 3) & 255u;
            if (!facility) facility = 1;
            begin = i + 1;
        }
    }
    if (end > begin && record.text[end - 1] == '\n') --end;
    record.priority = (uint16_t)((facility << 3) | level);
    record.length = (uint16_t)(end - begin);
    __builtin_memmove(record.text, record.text + begin, record.length);
    printk_store(&record);
    if (printk_console_allowed(record.priority)) console_write_len(record.text, record.length);
    return (int)length;
}

/** @brief Copy a slice of a syslog record, including the prefix of each line. */
static size_t syslog_record_text(const struct printk_record *record, bool show_time,
                                 char *buffer, size_t capacity, size_t *skip)
{
    char prefix[PRINTK_PREFIX_MAX];
    size_t prefix_length = printk_text_prefix(prefix, record->priority, record->timestamp,
                                               true, show_time);
    size_t copied = 0, start = 0;
    do {
        size_t end = start;
        while (end < record->length && record->text[end] != '\n') ++end;
        const char *spans[] = {prefix, record->text + start, "\n"};
        const size_t lengths[] = {prefix_length, end - start, 1};
        for (unsigned i = 0; i < 3 && copied < capacity; ++i) {
            if (*skip >= lengths[i]) {
                *skip -= lengths[i];
                continue;
            }
            size_t bytes = lengths[i] - *skip;
            if (bytes > capacity - copied) bytes = capacity - copied;
            __builtin_memcpy(buffer + copied, spans[i] + *skip, bytes);
            copied += bytes;
            *skip = 0;
        }
        start = end + 1;
    } while (start <= record->length && copied < capacity);
    return copied;
}

/** @brief Calculate the text length without copying message data under lock. */
static size_t syslog_desc_length(const struct printk_descriptor *desc, bool show_time)
{
    char prefix[PRINTK_PREFIX_MAX];
    return (size_t)desc->lines * printk_text_prefix(prefix, desc->priority,
                       desc->timestamp, true, show_time) + desc->length + 1;
}

/** @copydoc printk_panic_snapshot */
size_t printk_panic_snapshot(char *buffer, size_t capacity)
{
    unsigned long flags;
    local_irq_save(flags);
    if (!raw_spin_trylock(&ring_lock)) {
        local_irq_restore(flags);
        return 0;
    }
    uint64_t end = kmsg_next_sequence(), first = end;
    size_t space = capacity;
    while (first > head_sequence) {
        size_t length = syslog_desc_length(desc_at(first - 1), true);
        if (length > space) break;
        space -= length;
        --first;
    }
    size_t used = 0;
    while (first < end) {
        struct printk_record record;
        size_t skip = 0;
        load_record_locked(first++, &record);
        used += syslog_record_text(&record, true, buffer + used, capacity - used, &skip);
    }
    raw_spin_unlock(&ring_lock);
    local_irq_restore(flags);
    return used;
}

/** @brief Select newest whole records fitting a legacy snapshot. */
static uint64_t syslog_snapshot(uint64_t *end, size_t capacity, bool show_time,
                                 bool clear_after)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&ring_lock, flags);
    uint64_t first = kmsg_clear_sequence();
    if (first < head_sequence) first = head_sequence;
    *end = kmsg_next_sequence();
    uint64_t start = *end;
    while (start > first) {
        size_t length = syslog_desc_length(desc_at(start - 1), show_time);
        if (length > capacity) break;
        capacity -= length;
        --start;
    }
    if (clear_after) __atomic_store_n(&clear_sequence, *end, __ATOMIC_RELEASE);
    raw_spin_unlock_irqrestore(&ring_lock, flags);
    return start;
}

/** @brief Return the remaining byte count at the shared legacy read cursor. */
static int syslog_unread(bool show_time)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&ring_lock, flags);
    uint64_t end = kmsg_next_sequence();
    uint64_t start = stream_sequence < head_sequence ? head_sequence : stream_sequence;
    size_t length = 0;
    for (uint64_t i = start; i < end; ++i) length += syslog_desc_length(desc_at(i), show_time);
    if (start == stream_sequence && length > stream_offset) length -= stream_offset;
    raw_spin_unlock_irqrestore(&ring_lock, flags);
    return (int)length;
}

/** @brief Move the global byte cursor, retaining a partially read formatted line. */
static int syslog_stream(char *buffer, size_t cap, bool show_time)
{
    struct printk_record record;
    size_t written = 0;
    uint64_t end = kmsg_next_sequence();
    while (stream_sequence < end && written < cap) {
        uint64_t next = stream_sequence;
        int rc = printk_next_record(&next, &record);
        if (rc == -EPIPE) {
            stream_sequence = next;
            stream_offset = 0;
            continue;
        }
        if (rc) break;
        size_t skip = stream_offset;
        size_t remaining = cap - written;
        size_t bytes = syslog_record_text(&record, show_time, buffer + written, remaining, &skip);
        written += bytes;
        if (bytes == remaining) {
            /* Detect equality without counting/copying the rest into user memory. */
            char extra;
            skip = stream_offset + bytes;
            if (syslog_record_text(&record, show_time, &extra, 1, &skip)) {
                stream_offset += bytes;
                break;
            }
        }
        stream_sequence = next;
        stream_offset = 0;
    }
    return written ? (int)written : cap ? -EAGAIN : 0;
}

/** @copydoc printk_syslog */
int printk_syslog(enum syslog_action action, char *buffer, size_t capacity)
{
    bool show_time = printk_time_enabled();
    if (action == SYSLOG_ACTION_CLEAR) {
        uint64_t flags;
        raw_spin_lock_irqsave(&ring_lock, flags);
        __atomic_store_n(&clear_sequence, kmsg_next_sequence(), __ATOMIC_RELEASE);
        raw_spin_unlock_irqrestore(&ring_lock, flags);
        return 0;
    }
    if (action == SYSLOG_ACTION_SIZE_UNREAD) return syslog_unread(show_time);
    if (action == SYSLOG_ACTION_READ) return syslog_stream(buffer, capacity, show_time);
    uint64_t end;
    uint64_t sequence = syslog_snapshot(&end, capacity, show_time, action == SYSLOG_ACTION_READ_CLEAR);
    size_t written = 0;
    while (sequence < end && written < capacity) {
        struct printk_record record;
        int rc = printk_next_record(&sequence, &record);
        if (rc == -EPIPE) continue;
        if (rc) break;
        size_t skip = 0;
        written += syslog_record_text(&record, show_time, buffer + written,
                                      capacity - written, &skip);
    }
    return (int)written;
}

/** @copydoc printk_syslog_read_user */
int printk_syslog_read_user(struct task_struct *task, enum syslog_action action,
                            uint64_t address, size_t length)
{
    if (!length) return 0;
    if (address < RELIEFNT_USER_BASE || address >= RELIEFNT_USER_TOP ||
        length > RELIEFNT_USER_TOP - address) return -EFAULT;
    size_t prepared = 0;
    while (prepared < length) {
        size_t part = length - prepared;
        if (part > SWAP_USER_RANGE_MAX) part = SWAP_USER_RANGE_MAX;
        int status = swap_prepare_user_range(task, address + prepared, part, true);
        if (status == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
        if (status < 0 || !user_range_writable(address + prepared, part)) return -EFAULT;
        prepared += part;
    }
    return printk_syslog(action, (void *)(uintptr_t)address, length);
}

/** @copydoc printk_stream_read_user */
int printk_stream_read_user(struct task_struct *task, uint64_t address, size_t length, bool nonblock)
{
    if (!length) return 0;
    kernel_poll_wait_remove(task);
    for (;;) {
        uint64_t generation = kernel_poll_readiness_generation();
        if (printk_stream_poll(NULL)) {
            return printk_syslog_read_user(task, SYSLOG_ACTION_READ, address, length);
        }
        if (nonblock) return -EAGAIN;
        if (sched_task_pending(task) & ~task->blocked_signals) return -EINTR;
        int parked = kernel_poll_wait_current(generation, 0);
        if (parked > 0) return KERNEL_SYSCALL_BLOCKED;
        if (parked < 0) return parked;
    }
}

/** @copydoc printk_stream_poll */
short printk_stream_poll(uint64_t *generation)
{
    uint64_t next = kmsg_next_sequence();
    if (generation) *generation = next;
    return stream_sequence < next ? POLLIN | POLLRDNORM : 0;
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
