/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _ASM_GENERIC_QSPINLOCK_TYPES_H
#define _ASM_GENERIC_QSPINLOCK_TYPES_H
#include <linux/atomic.h>

typedef struct qspinlock {
    union {
        atomic_t val;
        struct { u8 locked, pending; };
        struct { u16 locked_pending, tail; };
    };
} arch_spinlock_t;
#define __ARCH_SPIN_LOCK_UNLOCKED { .val = ATOMIC_INIT(0) }
#define _Q_LOCKED_OFFSET 0
#define _Q_LOCKED_BITS 8
#define _Q_LOCKED_MASK 0xffU
#define _Q_LOCKED_VAL 1U
#define _Q_PENDING_OFFSET 8
#define _Q_PENDING_BITS 8
#define _Q_PENDING_MASK 0xff00U
#define _Q_PENDING_VAL (1U << _Q_PENDING_OFFSET)
#define _Q_TAIL_IDX_OFFSET 16
#define _Q_TAIL_IDX_BITS 2
#define _Q_TAIL_IDX_MASK (3U << _Q_TAIL_IDX_OFFSET)
#define _Q_TAIL_CPU_OFFSET 18
#define _Q_TAIL_CPU_BITS 14
#define _Q_TAIL_CPU_MASK (0x3fffU << _Q_TAIL_CPU_OFFSET)
#define _Q_TAIL_OFFSET _Q_TAIL_IDX_OFFSET
#define _Q_TAIL_MASK (_Q_TAIL_IDX_MASK | _Q_TAIL_CPU_MASK)
#endif
