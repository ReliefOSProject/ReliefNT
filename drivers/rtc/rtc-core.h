/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RTC_CORE_H
#define RTC_CORE_H
#include <linux/rtc.h>

#ifdef CONFIG_RTC_INTF_DEV
int rtc_dev_init(void);
void rtc_dev_prepare(struct rtc_device *rtc);
#else
static inline int rtc_dev_init(void) { return 0; }
static inline void rtc_dev_prepare(struct rtc_device *rtc) { (void)rtc; }
#endif
#ifdef CONFIG_RTC_INTF_SYSFS
const struct attribute_group **rtc_get_dev_attribute_groups(void);
#else
static inline const struct attribute_group **rtc_get_dev_attribute_groups(void) { return NULL; }
#endif
#endif
