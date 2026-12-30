/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DEV_PRINTK_H_
#define _LINUX_DEV_PRINTK_H_
#include <linux/printk.h>
struct device;
#define PRINTK_INFO_SUBSYSTEM_LEN 16
#define PRINTK_INFO_DEVICE_LEN 48
struct dev_printk_info {
    char subsystem[PRINTK_INFO_SUBSYSTEM_LEN];
    char device[PRINTK_INFO_DEVICE_LEN];
};
int dev_vprintk_emit(int level, const struct device *dev, const char *fmt, va_list args)
    __attribute__((format(printf, 3, 0)));
int dev_printk_emit(int level, const struct device *dev, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
void _dev_printk(const char *level, const struct device *dev, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
int dev_err_probe(const struct device *dev, int err, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
#define DECLARE_DEV_PRINTK(name) \
    void _dev_##name(const struct device *dev, const char *fmt, ...) \
        __attribute__((format(printf, 2, 3)))
DECLARE_DEV_PRINTK(emerg);
DECLARE_DEV_PRINTK(alert);
DECLARE_DEV_PRINTK(crit);
DECLARE_DEV_PRINTK(err);
DECLARE_DEV_PRINTK(warn);
DECLARE_DEV_PRINTK(notice);
DECLARE_DEV_PRINTK(info);
#undef DECLARE_DEV_PRINTK
#ifndef dev_fmt
#define dev_fmt(fmt) fmt
#endif
#define dev_printk(level, dev, fmt, ...) _dev_printk(level, dev, dev_fmt(fmt), ##__VA_ARGS__)
#define dev_emerg(dev, fmt, ...) _dev_emerg(dev, dev_fmt(fmt), ##__VA_ARGS__)
#define dev_alert(dev, fmt, ...) _dev_alert(dev, dev_fmt(fmt), ##__VA_ARGS__)
#define dev_crit(dev, fmt, ...) _dev_crit(dev, dev_fmt(fmt), ##__VA_ARGS__)
#define dev_err(dev, fmt, ...) _dev_err(dev, dev_fmt(fmt), ##__VA_ARGS__)
#define dev_warn(dev, fmt, ...) _dev_warn(dev, dev_fmt(fmt), ##__VA_ARGS__)
#define dev_notice(dev, fmt, ...) _dev_notice(dev, dev_fmt(fmt), ##__VA_ARGS__)
#define dev_info(dev, fmt, ...) _dev_info(dev, dev_fmt(fmt), ##__VA_ARGS__)
#ifdef DEBUG
#define dev_dbg(dev, fmt, ...) dev_printk(KERN_DEBUG, dev, fmt, ##__VA_ARGS__)
#else
#define dev_dbg(dev, fmt, ...) do { if (0) dev_printk(KERN_DEBUG, dev, fmt, ##__VA_ARGS__); } while (0)
#endif
#endif
