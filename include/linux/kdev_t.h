/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_KDEV_T_H
#define RELIEFNT_LINUX_KDEV_T_H
#include <reliefnt/types.h>
#define MINORBITS 20
#define MINORMASK ((1U << MINORBITS) - 1)
#define MAJOR(dev) ((unsigned int)((dev) >> MINORBITS))
#define MINOR(dev) ((unsigned int)((dev) & MINORMASK))
#define MKDEV(major, minor) (((unsigned int)(major) << MINORBITS) | (minor))

/* Linux stat stores the low eight minor bits separately. */
static inline uint32_t new_decode_dev(uint32_t value)
{
    return MKDEV((value >> 8) & 0xfff, (value & 255) | ((value >> 12) & ~255U));
}
static inline uint32_t new_encode_dev(uint32_t dev)
{
    return (MAJOR(dev) << 8) | (MINOR(dev) & 255) | ((MINOR(dev) & ~255U) << 12);
}
#endif
