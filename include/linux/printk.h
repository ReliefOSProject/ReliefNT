/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_PRINTK_H
#define __LINUX_PRINTK_H
#include <linux/kern_levels.h>
#include <linux/stdarg.h>
#include <linux/types.h>

struct dev_printk_info;
int vprintk_emit(int facility, int level, const struct dev_printk_info *info,
                 const char *fmt, va_list args) __attribute__((format(printf, 4, 0)));
int vprintk(const char *fmt, va_list args) __attribute__((format(printf, 1, 0)));
int _printk(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static inline int printk_get_level(const char *buffer)
{
    if (!buffer || buffer[0] != KERN_SOH_ASCII) return 0;
    char c = buffer[1];
    return (c >= '0' && c <= '7') || c == 'c' ? c : 0;
}
static inline const char *printk_skip_level(const char *buffer)
{
    return printk_get_level(buffer) ? buffer + 2 : buffer;
}
#define printk(fmt, ...) _printk(fmt, ##__VA_ARGS__)
#ifndef pr_fmt
#define pr_fmt(fmt) fmt
#endif
extern int console_printk[4];
#define console_loglevel (console_printk[0])
#define default_message_loglevel (console_printk[1])
#define minimum_console_loglevel (console_printk[2])
#define default_console_loglevel (console_printk[3])

#define pr_emerg(fmt, ...) printk(KERN_EMERG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_alert(fmt, ...) printk(KERN_ALERT pr_fmt(fmt), ##__VA_ARGS__)
#define pr_crit(fmt, ...) printk(KERN_CRIT pr_fmt(fmt), ##__VA_ARGS__)
#define pr_err(fmt, ...) printk(KERN_ERR pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warn(fmt, ...) printk(KERN_WARNING pr_fmt(fmt), ##__VA_ARGS__)
#define pr_notice(fmt, ...) printk(KERN_NOTICE pr_fmt(fmt), ##__VA_ARGS__)
#define pr_info(fmt, ...) printk(KERN_INFO pr_fmt(fmt), ##__VA_ARGS__)
#define pr_cont(fmt, ...) printk(KERN_CONT fmt, ##__VA_ARGS__)
#ifdef DEBUG
#define pr_debug(fmt, ...) printk(KERN_DEBUG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_devel(fmt, ...) pr_debug(fmt, ##__VA_ARGS__)
#else
#define no_printk(fmt, ...) ({ if (0) _printk(fmt, ##__VA_ARGS__); 0; })
#define pr_debug(fmt, ...) no_printk(KERN_DEBUG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_devel(fmt, ...) pr_debug(fmt, ##__VA_ARGS__)
#endif
#endif
