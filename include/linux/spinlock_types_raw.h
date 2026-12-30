/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_SPINLOCK_TYPES_RAW_H
#define __LINUX_SPINLOCK_TYPES_RAW_H
#include <asm/spinlock_types.h>
typedef struct raw_spinlock { arch_spinlock_t raw_lock; } raw_spinlock_t;
#define __RAW_SPIN_LOCK_UNLOCKED(name) { .raw_lock = __ARCH_SPIN_LOCK_UNLOCKED }
#define DEFINE_RAW_SPINLOCK(name) raw_spinlock_t name = __RAW_SPIN_LOCK_UNLOCKED(name)
#endif
