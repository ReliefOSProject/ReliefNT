/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_IOPOLL_H
#define RELIEFNT_LINUX_IOPOLL_H
#include <asm/processor.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/ktime.h>

#define read_poll_timeout(op, val, cond, sleep_us, timeout_us, before, ...) \
({ \
    unsigned long __delay = (sleep_us); \
    u64 __timeout = (timeout_us); \
    ktime_t __start = ktime_get(); \
    if ((before) && __delay) usleep_range(__delay / 4 + 1, __delay); \
    for (;;) { \
        (val) = op(__VA_ARGS__); \
        if (cond) break; \
        if (__timeout && (u64)ktime_us_delta(ktime_get(), __start) > __timeout) { \
            (val) = op(__VA_ARGS__); \
            break; \
        } \
        if (__delay) usleep_range(__delay / 4 + 1, __delay); \
        cpu_relax(); \
    } \
    (cond) ? 0 : -ETIMEDOUT; \
})
#define readx_poll_timeout(op, addr, val, cond, delay_us, timeout_us) \
    read_poll_timeout(op, val, cond, delay_us, timeout_us, false, addr)
#define readb_poll_timeout(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout(readb, addr, val, cond, delay_us, timeout_us)
#define readw_poll_timeout(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout(readw, addr, val, cond, delay_us, timeout_us)
#define readl_poll_timeout(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout(readl, addr, val, cond, delay_us, timeout_us)
#define readq_poll_timeout(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout(readq, addr, val, cond, delay_us, timeout_us)

/* Atomic polls also run before the timer interrupt is live. Charge the
 * requested delay plus one nanosecond per iteration and sample once more
 * on expiry so callers can inspect the final device value. */
#define read_poll_timeout_atomic(op, val, cond, delay_us, timeout_us, before, ...) \
({ \
    const unsigned long __delay = (delay_us); \
    const u64 __timeout = (timeout_us); \
    const u64 __step = (u64)__delay * 1000; \
    s64 __left = __timeout * 1000; \
    if ((before) && __delay) { \
        udelay(__delay); \
        __left -= __step; \
    } \
    for (;;) { \
        (val) = op(__VA_ARGS__); \
        if (cond) \
            break; \
        if (__timeout && __left < 0) { \
            (val) = op(__VA_ARGS__); \
            break; \
        } \
        if (__delay) \
            udelay(__delay); \
        cpu_relax(); \
        if (__timeout) \
            __left -= __step + 1; \
    } \
    (cond) ? 0 : -ETIMEDOUT; \
})
#define readx_poll_timeout_atomic(op, addr, val, cond, delay_us, timeout_us) \
    read_poll_timeout_atomic(op, val, cond, delay_us, timeout_us, false, addr)
#define readb_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout_atomic(readb, addr, val, cond, delay_us, timeout_us)
#define readw_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout_atomic(readw, addr, val, cond, delay_us, timeout_us)
#define readl_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout_atomic(readl, addr, val, cond, delay_us, timeout_us)
#define readq_poll_timeout_atomic(addr, val, cond, delay_us, timeout_us) \
    readx_poll_timeout_atomic(readq, addr, val, cond, delay_us, timeout_us)
#endif
