/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_KMSG_H
#define RELIEFNT_KMSG_H

#include <reliefnt/types.h>

#define KMSG_MESSAGE_MAX 1024u

/** @brief Append one complete kernel or userspace record to the shared log.
 * @param priority Syslog facility and priority byte.
 * @param timestamp Monotonic microseconds since boot.
 * @param text Borrowed kernel buffer.
 * @param length Message length, excluding the record terminator.
 * IRQ safe. Readers are notified from the timer so this path can run with
 * scheduler and driver locks held.
 */
void kmsg_append(unsigned priority, uint64_t timestamp, const char *text, size_t length);

/** @brief Snapshot the head of the log.
 * @return Sequence of the oldest retained record, or the tail if empty.
 */
uint64_t kmsg_first_sequence(void);

/** @brief Snapshot the tail of the log.
 * @return Sequence where the next record will be appended.
 */
uint64_t kmsg_next_sequence(void);

/** @brief Snapshot Linux poll bits for a reader sequence.
 * @param sequence Next sequence belonging to the open file description.
 * @return Readable when a record is available, with error/priority on overrun.
 */
short kmsg_readiness(uint64_t sequence);

/** @brief Read and advance one shared open-file log cursor.
 * @param sequence In/out next sequence, serialized by the caller.
 * @param buffer Validated writable buffer, accessed outside the ring lock.
 * @param capacity Available bytes.
 * @return Complete ABI record length, EAGAIN when empty, EPIPE on overrun,
 * or EINVAL if the consumed record exceeds the supplied capacity.
 */
int kmsg_read_record(uint64_t *sequence, char *buffer, size_t capacity);

/** @brief Mirror a write from a validated user buffer into the log.
 * @param buffer Validated readable source.
 * @param length Original byte count.
 * @return Accepted count or EINVAL for a message exceeding the device limit.
 */
int kmsg_write_record(const char *buffer, size_t length);

/** @brief Publish any accumulated log readiness changes from the boot CPU timer. */
void kmsg_notify_readers(void);

#endif
