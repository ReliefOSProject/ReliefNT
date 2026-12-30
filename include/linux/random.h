/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_RANDOM_H
#define _LINUX_RANDOM_H
#include <linux/types.h>
#include <uapi/linux/random.h>

void get_random_bytes(void *buf, size_t len);
u8 get_random_u8(void);
u16 get_random_u16(void);
u32 get_random_u32(void);
/** @brief Return a uniformly distributed value less than ceil. */
u32 __get_random_u32_below(u32 ceil);
static inline u32 get_random_u32_below(u32 ceil) { return __get_random_u32_below(ceil); }
static inline u32 get_random_u32_above(u32 floor)
{
    return floor + 1 + get_random_u32_below(~floor);
}
static inline u32 get_random_u32_inclusive(u32 floor, u32 ceil)
{
    return floor + get_random_u32_below(ceil - floor + 1);
}
u64 get_random_u64(void);
bool rng_is_initialized(void);
void add_device_randomness(const void *buf, size_t len);
#endif
