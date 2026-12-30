/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RTC_H_
#define _LINUX_RTC_H_
#include <linux/bitops.h>
#include <linux/cdev.h>
#include <linux/hrtimer.h>
#include <linux/module.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <uapi/linux/rtc.h>

struct seq_file;
struct rtc_class_ops {
    int (*ioctl)(struct device *, unsigned int, unsigned long);
    int (*read_time)(struct device *, struct rtc_time *);
    int (*set_time)(struct device *, struct rtc_time *);
    int (*read_alarm)(struct device *, struct rtc_wkalrm *);
    int (*set_alarm)(struct device *, struct rtc_wkalrm *);
    int (*proc)(struct device *, struct seq_file *);
    int (*alarm_irq_enable)(struct device *, unsigned int);
    int (*read_offset)(struct device *, long *);
    int (*set_offset)(struct device *, long);
    int (*param_get)(struct device *, struct rtc_param *);
    int (*param_set)(struct device *, struct rtc_param *);
};

struct rtc_device;
struct rtc_timer {
    struct timerqueue_node node;
    ktime_t period;
    void (*func)(struct rtc_device *rtc);
    struct rtc_device *rtc;
    int enabled;
};

#define RTC_DEV_BUSY 0
#define RTC_NO_CDEV 1
struct rtc_device {
    struct device dev;
    struct module *owner;
    int id;
    const struct rtc_class_ops *ops;
    struct mutex ops_lock;
    struct cdev char_dev;
    unsigned long flags;
    unsigned long irq_data;
    spinlock_t irq_lock;
    wait_queue_head_t irq_queue;
    struct fasync_struct *async_queue;
    int irq_freq, max_user_freq;
    struct timerqueue_head timerqueue;
    struct rtc_timer aie_timer, uie_rtctimer;
    struct work_struct irqwork;
    struct hrtimer pie_timer;
    int pie_enabled;
    unsigned long set_offset_nsec;
    unsigned long features[BITS_TO_LONGS(RTC_FEATURE_CNT)];
    time64_t range_min;
    timeu64_t range_max, alarm_offset_max;
    time64_t start_secs, offset_secs;
    bool set_start_time;
};
#define to_rtc_device(d) container_of(d, struct rtc_device, dev)
#define RTC_TIMESTAMP_BEGIN_0000 (-62167219200LL)
#define RTC_TIMESTAMP_BEGIN_1900 (-2208988800LL)
#define RTC_TIMESTAMP_BEGIN_2000 946684800LL
#define RTC_TIMESTAMP_END_2063 2966371199LL
#define RTC_TIMESTAMP_END_2079 3471292799LL
#define RTC_TIMESTAMP_END_2099 4102444799LL
#define RTC_TIMESTAMP_END_2199 7258118399LL
#define RTC_TIMESTAMP_END_9999 253402300799LL

/** @brief Calendar helpers use months 0..11 and years since 1900 in rtc_time. */
int rtc_month_days(unsigned int month, unsigned int year);
int rtc_year_days(unsigned int day, unsigned int month, unsigned int year);
int rtc_valid_tm(struct rtc_time *tm);
time64_t rtc_tm_to_time64(struct rtc_time *tm);
void rtc_time64_to_tm(time64_t time, struct rtc_time *tm);
ktime_t rtc_tm_to_ktime(struct rtc_time tm);
struct rtc_time rtc_ktime_to_tm(ktime_t kt);
static inline time64_t rtc_tm_sub(struct rtc_time *lhs, struct rtc_time *rhs)
{
    return rtc_tm_to_time64(lhs) - rtc_tm_to_time64(rhs);
}

/** @brief Allocate an RTC with lifetime tied to the parent driver binding. */
struct rtc_device *devm_rtc_allocate_device(struct device *dev);
int __devm_rtc_register_device(struct module *owner, struct rtc_device *rtc);
#define devm_rtc_register_device(rtc) __devm_rtc_register_device(THIS_MODULE, (rtc))
struct rtc_device *devm_rtc_device_register(struct device *dev, const char *name,
                                            const struct rtc_class_ops *ops, struct module *owner);
struct rtc_device *rtc_class_open(const char *name);
void rtc_class_close(struct rtc_device *rtc);
int rtc_read_time(struct rtc_device *rtc, struct rtc_time *tm);
int rtc_set_time(struct rtc_device *rtc, struct rtc_time *tm);
int __rtc_read_alarm(struct rtc_device *rtc, struct rtc_wkalrm *alarm);
int rtc_read_alarm(struct rtc_device *rtc, struct rtc_wkalrm *alarm);
int rtc_set_alarm(struct rtc_device *rtc, struct rtc_wkalrm *alarm);
int rtc_alarm_irq_enable(struct rtc_device *rtc, unsigned int enabled);
int rtc_read_offset(struct rtc_device *rtc, long *offset);
int rtc_set_offset(struct rtc_device *rtc, long offset);
void rtc_timer_init(struct rtc_timer *timer, void (*func)(struct rtc_device *), struct rtc_device *rtc);
int rtc_timer_start(struct rtc_device *rtc, struct rtc_timer *timer, ktime_t expires, ktime_t period);
void rtc_timer_cancel(struct rtc_device *rtc, struct rtc_timer *timer);
void rtc_timer_do_work(struct work_struct *work);
void rtc_handle_legacy_irq(struct rtc_device *rtc, int num, int mode);
void rtc_aie_update_irq(struct rtc_device *rtc);
void rtc_uie_update_irq(struct rtc_device *rtc);
enum hrtimer_restart rtc_pie_update_irq(struct hrtimer *timer);
int rtc_irq_set_state(struct rtc_device *rtc, int enabled);
int rtc_irq_set_freq(struct rtc_device *rtc, int freq);
int rtc_update_irq_enable(struct rtc_device *rtc, unsigned int enabled);
void rtc_update_irq(struct rtc_device *rtc, unsigned long num, unsigned long events);
#endif
