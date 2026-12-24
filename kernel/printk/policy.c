/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/kmsg.h>
#include <reliefnt/time.h>
#include <linux/errno.h>

enum devkmsg_mode { DEVKMSG_RATELIMIT, DEVKMSG_ON, DEVKMSG_OFF };
static const char *const devkmsg_names[] = {"ratelimit", "on", "off"};

enum { LEVEL_CURRENT, LEVEL_MESSAGE, LEVEL_MINIMUM, LEVEL_DEFAULT, LEVEL_COUNT };
static unsigned levels[LEVEL_COUNT] = {7, PRINTK_WARNING, 1, 7};
static int saved_loglevel = -1;
static bool show_time = true;
static bool ignore_loglevel;
static bool dmesg_restrict = true;
static enum devkmsg_mode devkmsg_mode;
static bool devkmsg_locked;

/** @brief Compare one bounded token without accessing text beyond it. */
static bool policy_token(const char *text, size_t length, const char *word)
{
    return length == __builtin_strlen(word) && !__builtin_memcmp(text, word, length);
}

/** @brief Parse one of the upstream printk.devkmsg mode strings. */
static int devkmsg_parse(const char *text, size_t length)
{
    for (unsigned i = 0; i < sizeof(devkmsg_names) / sizeof(devkmsg_names[0]); ++i)
        if (policy_token(text, length, devkmsg_names[i])) return (int)i;
    return -EINVAL;
}

/** @copydoc printk_configure */
void printk_configure(const char *cmdline)
{
    levels[LEVEL_CURRENT] = levels[LEVEL_DEFAULT];
    show_time = true;
    ignore_loglevel = false;
    devkmsg_mode = DEVKMSG_RATELIMIT;
    devkmsg_locked = false;
    while (cmdline && *cmdline) {
        while (*cmdline && (unsigned char)*cmdline <= ' ') ++cmdline;
        const char *start = cmdline;
        while ((unsigned char)*cmdline > ' ') ++cmdline;
        size_t length = (size_t)(cmdline - start);
        if (policy_token(start, length, "--")) break;
        if (policy_token(start, length, "quiet")) levels[LEVEL_CURRENT] = 4;
        else if (policy_token(start, length, "debug")) levels[LEVEL_CURRENT] = 8;
        else if (policy_token(start, length, "ignore_loglevel")) ignore_loglevel = true;
        else if (length == 10 && !__builtin_memcmp(start, "loglevel=", 9) &&
                 start[9] >= '0' && start[9] <= '8') levels[LEVEL_CURRENT] = start[9] - '0';
        else if (length > 12 && !__builtin_memcmp(start, "printk.time=", 12)) {
            const char *value = start + 12;
            size_t size = length - 12;
            if (policy_token(value, size, "0") || policy_token(value, size, "n") ||
                policy_token(value, size, "N") || policy_token(value, size, "false") ||
                policy_token(value, size, "off")) show_time = false;
            if (policy_token(value, size, "1") || policy_token(value, size, "y") ||
                policy_token(value, size, "Y") || policy_token(value, size, "true") ||
                policy_token(value, size, "on")) show_time = true;
        } else if (length > 15 && !__builtin_memcmp(start, "printk.devkmsg=", 15)) {
            int mode = devkmsg_parse(start + 15, length - 15);
            if (mode >= 0) {
                devkmsg_mode = (enum devkmsg_mode)mode;
                devkmsg_locked = true;
            }
        }
    }
}

/** @copydoc printk_default_message_level */
unsigned printk_default_message_level(void)
{
    return __atomic_load_n(&levels[LEVEL_MESSAGE], __ATOMIC_RELAXED);
}

/** @copydoc printk_console_allowed */
bool printk_console_allowed(unsigned priority)
{
    return (priority & 7u) < __atomic_load_n(&levels[LEVEL_CURRENT], __ATOMIC_RELAXED) ||
           ignore_loglevel;
}

/** @copydoc printk_time_enabled */
bool printk_time_enabled(void)
{
    return show_time;
}

/** @copydoc printk_dmesg_restricted */
bool printk_dmesg_restricted(void)
{
    return __atomic_load_n(&dmesg_restrict, __ATOMIC_RELAXED);
}

/** @copydoc kmsg_open_enabled */
bool kmsg_open_enabled(void)
{
    return __atomic_load_n(&devkmsg_mode, __ATOMIC_RELAXED) != DEVKMSG_OFF;
}

/** @copydoc printk_devkmsg_allow */
bool printk_devkmsg_allow(uint64_t *limit)
{
    enum devkmsg_mode mode = __atomic_load_n(&devkmsg_mode, __ATOMIC_RELAXED);
    if (mode != DEVKMSG_RATELIMIT) return mode == DEVKMSG_ON;
    /* A canonical kmsg OFD is updated under the syscall execution transaction.
     * Store the start of the five-second period and its count in aux2. */
    unsigned used = (unsigned)(*limit & 15u);
    uint64_t since = *limit >> 4;
    uint64_t now = time_uptime_us();
    if (!used || (now >= since && now - since >= 5000000u)) {
        since = now;
        used = 0;
    }
    if (used >= 10u) return false;
    *limit = (since << 4) | (used + 1);
    return true;
}

/** @copydoc printk_console_control */
int printk_console_control(enum syslog_action action, int level)
{
    unsigned current = __atomic_load_n(&levels[LEVEL_CURRENT], __ATOMIC_RELAXED);
    unsigned minimum = levels[LEVEL_MINIMUM];
    switch (action) {
    case SYSLOG_ACTION_CONSOLE_OFF:
        if (saved_loglevel < 0) saved_loglevel = (int)current;
        current = minimum;
        break;
    case SYSLOG_ACTION_CONSOLE_ON:
        if (saved_loglevel < 0) return 0;
        current = (unsigned)saved_loglevel;
        saved_loglevel = -1;
        break;
    case SYSLOG_ACTION_CONSOLE_LEVEL:
        if (level < 1 || level > 8) return -EINVAL;
        current = (unsigned)level < minimum ? minimum : (unsigned)level;
        saved_loglevel = -1;
        break;
    default:
        return -EINVAL;
    }
    __atomic_store_n(&levels[LEVEL_CURRENT], current, __ATOMIC_RELAXED);
    return 0;
}

/** @copydoc printk_sysctl_key */
enum printk_sysctl printk_sysctl_key(const char *path)
{
    if (!path) return PRINTK_SYSCTL_NONE;
    if (!__builtin_strcmp(path, "/proc/sys/kernel/printk")) return PRINTK_SYSCTL_LEVELS;
    if (!__builtin_strcmp(path, "/proc/sys/kernel/dmesg_restrict")) return PRINTK_SYSCTL_RESTRICT;
    if (!__builtin_strcmp(path, "/proc/sys/kernel/printk_devkmsg")) return PRINTK_SYSCTL_DEVKMSG;
    return PRINTK_SYSCTL_NONE;
}

/** @copydoc printk_sysctl_read */
int printk_sysctl_read(enum printk_sysctl key, char *buffer, size_t capacity)
{
    char text[16];
    size_t used = 0;
    switch (key) {
    case PRINTK_SYSCTL_LEVELS:
        for (unsigned i = 0; i < LEVEL_COUNT; ++i) {
            if (i) text[used++] = '\t';
            text[used++] = (char)('0' + __atomic_load_n(&levels[i], __ATOMIC_RELAXED));
        }
        break;
    case PRINTK_SYSCTL_RESTRICT:
        text[used++] = printk_dmesg_restricted() ? '1' : '0';
        break;
    case PRINTK_SYSCTL_DEVKMSG: {
        const char *name = devkmsg_names[__atomic_load_n(&devkmsg_mode, __ATOMIC_RELAXED)];
        used = __builtin_strlen(name);
        __builtin_memcpy(text, name, used);
        break;
    }
    default:
        return -ENOENT;
    }
    if (capacity < used + 2) return -EINVAL;
    text[used++] = '\n';
    text[used++] = 0;
    __builtin_memcpy(buffer, text, used);
    return 0;
}

/** @brief Test for the ASCII whitespace used by integer sysctl inputs. */
static bool printk_space(char ch)
{
    return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

/** @copydoc printk_sysctl_write */
int printk_sysctl_write(enum printk_sysctl key, uint64_t offset,
                       const char *buffer, size_t length)
{
    if (offset || !length || length > 64) return -EINVAL;
    while (length && printk_space(*buffer)) {
        ++buffer;
        --length;
    }
    while (length && printk_space(buffer[length - 1])) --length;
    if (!length) return -EINVAL;

    if (key == PRINTK_SYSCTL_DEVKMSG) {
        if (devkmsg_locked) return -EINVAL;
        int mode = devkmsg_parse(buffer, length);
        if (mode < 0) return mode;
        __atomic_store_n(&devkmsg_mode, (enum devkmsg_mode)mode, __ATOMIC_RELAXED);
        return 0;
    }
    if (key == PRINTK_SYSCTL_RESTRICT) {
        if (length != 1 || (*buffer != '0' && *buffer != '1')) return -EINVAL;
        __atomic_store_n(&dmesg_restrict, *buffer == '1', __ATOMIC_RELAXED);
        return 0;
    }
    if (key != PRINTK_SYSCTL_LEVELS) return -ENOENT;

    unsigned requested[LEVEL_COUNT];
    unsigned count = 0;
    for (size_t i = 0; i < length;) {
        if (count == LEVEL_COUNT || buffer[i] < '0' || buffer[i] > '8') return -EINVAL;
        requested[count++] = (unsigned)(buffer[i++] - '0');
        if (i < length && !printk_space(buffer[i])) return -EINVAL;
        while (i < length && printk_space(buffer[i])) ++i;
    }
    if ((count > LEVEL_MESSAGE && requested[LEVEL_MESSAGE] > PRINTK_DEBUG) ||
        (count > LEVEL_MINIMUM && !requested[LEVEL_MINIMUM])) return -EINVAL;
    for (unsigned i = 0; i < count; ++i)
        __atomic_store_n(&levels[i], requested[i], __ATOMIC_RELAXED);
    return 0;
}
