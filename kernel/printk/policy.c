/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/kmsg.h>
#include <reliefnt/time.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <linux/sysctl.h>
#include <linux/string.h>

enum devkmsg_mode { DEVKMSG_RATELIMIT, DEVKMSG_ON, DEVKMSG_OFF };
static const char *const devkmsg_names[] = {"ratelimit", "on", "off"};

enum { LEVEL_CURRENT, LEVEL_MESSAGE, LEVEL_MINIMUM, LEVEL_DEFAULT, LEVEL_COUNT };
#define levels console_printk
static int saved_loglevel = -1;
static bool show_time = true;
static bool ignore_loglevel;
int dmesg_restrict = 1;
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
    return (priority & 7u) < (unsigned)__atomic_load_n(&levels[LEVEL_CURRENT], __ATOMIC_RELAXED) ||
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
     * Store the start of the five-second period and its count per open. */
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

#ifdef CONFIG_PROC_SYSCTL
int devkmsg_sysctl_set_loglvl(const struct ctl_table *table, int write, void *buf,
                              size_t *len, loff_t *pos)
{
    if (write && devkmsg_locked) return -EINVAL;
    char name[sizeof("ratelimit")];
    const char *mode = devkmsg_names[__atomic_load_n(&devkmsg_mode, __ATOMIC_RELAXED)];
    memcpy(name, mode, strlen(mode) + 1);
    struct ctl_table tmp = *table;
    tmp.data = name;
    int rc = proc_dostring(&tmp, write, buf, len, pos);
    if (rc || !write) return rc;
    int next = devkmsg_parse(name, strlen(name));
    if (next < 0) return next;
    __atomic_store_n(&devkmsg_mode, (enum devkmsg_mode)next, __ATOMIC_RELAXED);
    return 0;
}
#endif
