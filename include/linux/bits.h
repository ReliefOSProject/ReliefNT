/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_BITS_H
#define _LINUX_BITS_H

#include <uapi/linux/const.h>
#define BITS_PER_BYTE 8
#define BITS_PER_LONG (__SIZEOF_LONG__ * BITS_PER_BYTE)
#define BITS_PER_LONG_LONG (__SIZEOF_LONG_LONG__ * BITS_PER_BYTE)
#define BIT(nr) _BITUL(nr)
#define BIT_ULL(nr) _BITULL(nr)
#define BIT_MASK(nr) BIT((nr) % BITS_PER_LONG)
#define BIT_WORD(nr) ((nr) / BITS_PER_LONG)
#define BIT_ULL_MASK(nr) BIT_ULL((nr) % BITS_PER_LONG_LONG)
#define BIT_ULL_WORD(nr) ((nr) / BITS_PER_LONG_LONG)
#define GENMASK(h, l) ((~0UL << (l)) & (~0UL >> (BITS_PER_LONG - 1 - (h))))
#define GENMASK_ULL(h, l) ((~0ULL << (l)) & (~0ULL >> (BITS_PER_LONG_LONG - 1 - (h))))
#endif
