/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/dev_printk.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/kmsg_dump.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/uio.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>
#include <reliefnt/console.h>
#include <reliefnt/kmsg.h>
#include <reliefnt/sched.h>
#include <reliefnt/time.h>
#include <linux/rculist.h>
#include <linux/spinlock.h>

static LIST_HEAD(dumpers);
static DEFINE_SPINLOCK(dumpers_lock);

int kmsg_dump_register(struct kmsg_dumper *dumper)
{
    if (!dumper || !dumper->dump) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&dumpers_lock, flags);
    int ret = dumper->registered ? -EBUSY : 0;
    if (!ret) {
        dumper->registered = true;
        list_add_tail_rcu(&dumper->list, &dumpers);
    }
    spin_unlock_irqrestore(&dumpers_lock, flags);
    return ret;
}
EXPORT_SYMBOL_GPL(kmsg_dump_register);

int kmsg_dump_unregister(struct kmsg_dumper *dumper)
{
    if (!dumper) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&dumpers_lock, flags);
    int ret = dumper->registered ? 0 : -EINVAL;
    if (!ret) {
        list_del_rcu(&dumper->list);
        dumper->registered = false;
    }
    spin_unlock_irqrestore(&dumpers_lock, flags);
    if (!ret) synchronize_rcu();
    return ret;
}
EXPORT_SYMBOL_GPL(kmsg_dump_unregister);

/** @brief Dispatch crash output without allocating or taking the registration lock. */
void kmsg_dump_desc(enum kmsg_dump_reason reason, const char *desc)
{
    struct kmsg_dump_detail detail = { .reason = reason, .description = desc };
    struct kmsg_dumper *dumper;
    rcu_read_lock();
    list_for_each_entry_rcu(dumper, &dumpers, list) {
        enum kmsg_dump_reason limit = dumper->max_reason ?: KMSG_DUMP_OOPS;
        if (reason <= limit) dumper->dump(dumper, &detail);
    }
    rcu_read_unlock();
}

/* A reader consumes complete records independently of all other opens. */
extern wait_queue_head_t log_wait;
struct devkmsg_user {
    uint64_t seq;
    uint64_t write_limit;
    struct mutex lock;
    char buffer[4 * (KMSG_MESSAGE_MAX + PRINTK_SUBSYSTEM_MAX + PRINTK_DEVICE_MAX) + 86];
};

static int devkmsg_open(struct inode *inode, struct file *file)
{
    (void)inode;
    if (!kmsg_open_enabled()) return -EPERM;
    if ((file->f_flags & O_ACCMODE) != O_WRONLY && printk_dmesg_restricted() &&
        !task_ns_capable(sched_current_task(), NULL, CAP_SYSLOG))
        return -EPERM;
    struct devkmsg_user *user = kzalloc(sizeof(*user), GFP_KERNEL);
    if (!user)
        return -ENOMEM;
    mutex_init(&user->lock);
    user->seq = kmsg_first_sequence();
    file->private_data = user;
    return 0;
}

static int devkmsg_release(struct inode *inode, struct file *file)
{
    (void)inode;
    struct devkmsg_user *user = file->private_data;
    mutex_destroy(&user->lock);
    kfree(user);
    return 0;
}

static ssize_t devkmsg_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    (void)pos;
    struct devkmsg_user *user = file->private_data;
    for (;;) {
        mutex_lock(&user->lock);
        int rc = kmsg_read_record(&user->seq, user->buffer, sizeof(user->buffer));
        if (rc > 0) {
            if (count < (size_t)rc)
                rc = -EINVAL;
            else if (copy_to_user(buf, user->buffer, rc))
                rc = -EFAULT;
        }
        mutex_unlock(&user->lock);
        if (rc != -EAGAIN || (file->f_flags & O_NONBLOCK))
            return rc;
        rc = wait_event_interruptible(log_wait, kmsg_readiness(user->seq));
        if (rc)
            return rc;
    }
}

/**
 * @brief Copy and publish one userspace record under its open file's rate limit.
 * @param iocb Write operation and its open file. @param from Source iterator.
 * @return Accepted byte count or a negative error code.
 */
static ssize_t devkmsg_write(struct kiocb *iocb, struct iov_iter *from)
{
    struct devkmsg_user *user = iocb->ki_filp->private_data;
    char text[KMSG_MESSAGE_MAX];
    size_t n = iov_iter_count(from);
    if (n > sizeof(text))
        return -EINVAL;
    if (!copy_from_iter_full(text, n, from))
        return -EFAULT;
    mutex_lock(&user->lock);
    ssize_t written = kmsg_write_record(text, n, &user->write_limit);
    mutex_unlock(&user->lock);
    return written;
}

static loff_t devkmsg_llseek(struct file *file, loff_t offset, int whence)
{
    if (offset)
        return -ESPIPE;
    struct devkmsg_user *user = file->private_data;
    mutex_lock(&user->lock);
    int rc = 0;
    switch (whence) {
    case SEEK_SET: user->seq = kmsg_first_sequence(); break;
    case SEEK_END: user->seq = kmsg_next_sequence(); break;
    case SEEK_DATA: user->seq = kmsg_clear_sequence(); break;
    default: rc = -EINVAL; break;
    }
    mutex_unlock(&user->lock);
    return rc;
}

static __poll_t devkmsg_poll(struct file *file, poll_table *wait)
{
    struct devkmsg_user *user = file->private_data;
    poll_wait(file, &log_wait, wait);
    return kmsg_readiness(user->seq);
}

const struct file_operations kmsg_fops = {
    .open = devkmsg_open,
    .release = devkmsg_release,
    .read = devkmsg_read,
    .write_iter = devkmsg_write,
    .llseek = devkmsg_llseek,
    .poll = devkmsg_poll,
};

/* Native console_log callers and existing modules retain their severity ABI. */
static const unsigned native_levels[] = {
    PRINTK_DEBUG, PRINTK_INFO, PRINTK_WARNING, PRINTK_ERR, PRINTK_EMERG,
};
static const char *const native_level_names[] = {
    "[DEBUG] ", "[INFO] ", "[WARN] ", "[ERROR] ", "[FATAL] ",
};

/**
 * @brief Translate the native logging severity into a syslog level.
 * @param level Native console severity. @return Mapped or default INFO severity.
 */
static unsigned native_priority(enum console_log_level level)
{
    return (unsigned)level <= CONSOLE_LOG_FATAL ? native_levels[level] : PRINTK_INFO;
}

/**
 * @brief Normalize the first component prefix written by a legacy caller.
 * @param message Writable record whose text and length may change.
 */
static void normalize_component(struct printk_record *message)
{
    char *text = message->text;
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

/**
 * @brief Copy a bounded device identifier, including its terminator.
 * @param out Destination buffer. @param capacity Destination size, at least one byte.
 * @param value Optional NUL-terminated device identifier.
 */
static void copy_identifier(char *out, size_t capacity, const char *value)
{
    size_t i = 0;
    for (; value && i + 1 < capacity && value[i]; ++i) out[i] = value[i];
    out[i] = 0;
}

/**
 * @brief Publish formatted kernel text before offering the record to the consoles.
 * @param priority Syslog facility and severity. @param flags Record flags.
 * @param legacy Whether to normalize the native component prefix.
 * @param subsystem Optional subsystem name. @param device Optional device identifier.
 * @param fmt Kernel format string. @param args Matching format arguments.
 * @return Number of bytes accepted before discarding the final line ending.
 */
static int emit_kernel(unsigned priority, unsigned flags, bool legacy,
                       const char *subsystem, const char *device,
                       const char *fmt, va_list args)
{
    if (!fmt || !*fmt) return 0;
    struct printk_record record;
    int length = vsnprintf(record.text, sizeof(record.text), fmt, args);
    if (length < 0) return 0;
    if ((size_t)length >= sizeof(record.text)) {
        static const char marker[] = " ... [truncated]";
        length = sizeof(record.text);
        memcpy(record.text + length - (sizeof(marker) - 1), marker, sizeof(marker) - 1);
    }
    record.length = (uint16_t)length;
    if (legacy) normalize_component(&record);
    int accepted = record.length;
    if (record.length && record.text[record.length - 1] == '\n') --record.length;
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

/** @copydoc vprintk_emit */
int vprintk_emit(int facility, int level, const struct dev_printk_info *info,
                 const char *fmt, va_list args)
{
    if (!fmt) return 0;
    unsigned int flags = 0;
    bool parse_level = level == LOGLEVEL_DEFAULT;
    int prefix;
    while ((prefix = printk_get_level(fmt))) {
        if (prefix == 'c') flags |= PRINTK_CONT;
        else if (parse_level) level = prefix - '0';
        fmt += 2;
    }
    if (level < 0 || level > LOGLEVEL_DEBUG) level = printk_default_message_level();
    unsigned int priority = ((facility & 0x1fu) << 3) | (unsigned int)level;
    return emit_kernel(priority, flags, false, info ? info->subsystem : NULL,
                       info ? info->device : NULL, fmt, args);
}
EXPORT_SYMBOL(vprintk_emit);

/** @copydoc vprintk */
int vprintk(const char *fmt, va_list args)
{
    return vprintk_emit(0, LOGLEVEL_DEFAULT, NULL, fmt, args);
}
EXPORT_SYMBOL(vprintk);

/** @copydoc _printk */
int _printk(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int length = vprintk(fmt, args);
    va_end(args);
    return length;
}
EXPORT_SYMBOL(_printk);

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
