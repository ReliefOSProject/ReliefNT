/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_KMSG_H
#define RELIEFNT_KMSG_H

#include <reliefnt/types.h>

#define KMSG_MESSAGE_MAX 1024u
#define PRINTK_BUFFER_SIZE (256u * 1024u)
#define PRINTK_DESCRIPTORS 4096u
#define PRINTK_SYSLOG_MAX ((PRINTK_BUFFER_SIZE + PRINTK_DESCRIPTORS) * (PRINTK_PREFIX_MAX + 1u))
#define PRINTK_SUBSYSTEM_MAX 32u
#define PRINTK_DEVICE_MAX 64u
#define PRINTK_PREFIX_MAX 32u
#define PRINTK_CONT 1u
#define PRINTK_DIRECT 2u

enum printk_level {
    PRINTK_EMERG, PRINTK_ALERT, PRINTK_CRIT, PRINTK_ERR,
    PRINTK_WARNING, PRINTK_NOTICE, PRINTK_INFO, PRINTK_DEBUG,
};

enum printk_sysctl {
    PRINTK_SYSCTL_NONE, PRINTK_SYSCTL_LEVELS, PRINTK_SYSCTL_RESTRICT, PRINTK_SYSCTL_DEVKMSG,
};

enum syslog_action {
    SYSLOG_ACTION_CLOSE, SYSLOG_ACTION_OPEN, SYSLOG_ACTION_READ,
    SYSLOG_ACTION_READ_ALL, SYSLOG_ACTION_READ_CLEAR, SYSLOG_ACTION_CLEAR,
    SYSLOG_ACTION_CONSOLE_OFF, SYSLOG_ACTION_CONSOLE_ON, SYSLOG_ACTION_CONSOLE_LEVEL,
    SYSLOG_ACTION_SIZE_UNREAD, SYSLOG_ACTION_SIZE_BUFFER,
};

struct printk_record {
    uint64_t timestamp;
    uint16_t priority;
    uint16_t length;
    uint8_t flags;
    char subsystem[PRINTK_SUBSYSTEM_MAX];
    char device[PRINTK_DEVICE_MAX];
    char text[KMSG_MESSAGE_MAX];
};

/** @brief Append one record and its optional device identifiers without allocating. */
void printk_store(const struct printk_record *record);
/** @brief Publish an emergency record only if the ring lock is immediately available. */
bool printk_store_emergency(const struct printk_record *record);
/** @brief Copy one record, advancing the cursor, or report EAGAIN or EPIPE. */
int printk_next_record(uint64_t *sequence, struct printk_record *record);
/** @brief Return the length of the common console or syslog prefix. */
size_t printk_text_prefix(char *out, unsigned priority, uint64_t timestamp,
                          bool syslog, bool show_time);

/** @brief Return the oldest retained sequence. */
uint64_t kmsg_first_sequence(void);
/** @brief Return the next sequence assigned to a new record. */
uint64_t kmsg_next_sequence(void);
/** @brief Return the legacy log-clear cursor, independently of eviction. */
uint64_t kmsg_clear_sequence(void);
/** @brief Return poll readiness for an independent record cursor. */
short kmsg_readiness(uint64_t sequence);
/** @brief Encode one whole Linux /dev/kmsg record into a validated buffer. */
int kmsg_read_record(uint64_t *sequence, char *buffer, size_t capacity);
/** @brief Write one user record and account for the per-open write limit. */
int kmsg_write_record(const char *buffer, size_t length, uint64_t *write_limit);
/** @brief Check whether the runtime policy allows a new /dev/kmsg open. */
bool kmsg_open_enabled(void);
/** @brief Admit one userspace write under the per-OFD logging policy. */
bool printk_devkmsg_allow(uint64_t *limit);
/** @brief Return the syslog level for producers omitting a priority. */
unsigned printk_default_message_level(void);
/** @brief Publish accumulated readiness and retry console delivery on the BSP tick. */
void kmsg_notify_readers(void);

/** @brief Initialize console and kmsg policy from the boot arguments. */
void printk_configure(const char *cmdline);
/** @brief Snapshot the level threshold used by console drivers. */
bool printk_console_allowed(unsigned priority);
/** @brief Report whether human-readable output carries a monotonic timestamp. */
bool printk_time_enabled(void);
/** @brief Report whether unprivileged legacy snapshots are disallowed. */
bool printk_dmesg_restricted(void);
/** @brief Map a supported procfs key to its printk setting. */
enum printk_sysctl printk_sysctl_key(const char *path);
/** @brief Format a setting into a NUL-terminated procfs buffer. */
int printk_sysctl_read(enum printk_sysctl key, char *buffer, size_t capacity);
/** @brief Apply one authorized, complete sysctl write. */
int printk_sysctl_write(enum printk_sysctl key, uint64_t offset,
                       const char *buffer, size_t length);
/** @brief Apply a privileged Linux syslog console-control operation. */
int printk_console_control(enum syslog_action action, int level);
/** @brief Read or advance the legacy syslog stream or its clear cursor. */
int printk_syslog(enum syslog_action action, char *buffer, size_t capacity);
/** @brief Retain a literal panic line if the ring is usable. */
void printk_panic_record(const char *text, size_t length);
/** @brief Copy the newest complete Linux-style lines if the ring is immediately available.
 * @param buffer Writable panic buffer. @param capacity Maximum bytes.
 * @return Bytes written, or zero when no whole record fits or a writer holds the lock.
 * Allocation-free and nonblocking. The caller owns fatal diagnostic output.
 */
size_t printk_panic_snapshot(char *buffer, size_t capacity);
struct task;
/** @brief Prepare and read a legacy snapshot or an already-ready stream.
 * @param task Execution-owned caller. @param action Legacy read selector.
 * @param address User destination. @param length Available destination bytes.
 * @return Bytes copied, an errno, or a swap-contention retry marker.
 * Validate the output in bounded swap slices before advancing any log cursor.
 */
int printk_syslog_read_user(struct task *task, enum syslog_action action,
                            uint64_t address, size_t length);
/** @brief Read the shared legacy stream, sleeping interruptibly at its tail.
 * @param task Execution-owned caller. @param address User destination.
 * @param length Available destination bytes. @param nonblock Return EAGAIN at the tail.
 * @return Bytes copied, an errno, or a syscall retry marker.
 */
int printk_stream_read_user(struct task *task, uint64_t address, size_t length, bool nonblock);
/** @brief Give poll the readiness and producer generation of the legacy stream. */
short printk_stream_poll(uint64_t *generation);

#endif
