/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PVCLOCK_H
#define RELIEFNT_PVCLOCK_H

#include <stdbool.h>
#include <reliefnt/vdso_data.h>

_Static_assert(sizeof(struct reliefnt_pvclock_time) == 32 &&
               __builtin_offsetof(struct reliefnt_pvclock_time, flags) == 29,
               "KVM clock ABI layout");

/** @brief Convert a version-consistent, stable KVM clock sample to nanoseconds.
 * @param time Shared KVM record; the registering CPU has validated CPUID.
 * @param cycles Serialized TSC reader invoked inside the version window.
 * @param out Receives the time in the KVM clock's epoch only on success.
 * @return True if the sample is stable across vCPUs and representable.
 * Bounded retries in both kernel and user contexts; no wait, writes or locks.
 */
static inline bool reliefnt_pvclock_read(const volatile struct reliefnt_pvclock_time *time,
                                        uint64_t (*cycles)(void), uint64_t *out)
{
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        uint32_t version = __atomic_load_n(&time->version, __ATOMIC_ACQUIRE);
        if (version & 1u) continue;
        uint64_t base_tsc = __atomic_load_n(&time->tsc_timestamp, __ATOMIC_RELAXED);
        uint64_t base_ns = __atomic_load_n(&time->system_time, __ATOMIC_RELAXED);
        uint32_t mult = __atomic_load_n(&time->multiplier, __ATOMIC_RELAXED);
        int shift = __atomic_load_n(&time->shift, __ATOMIC_RELAXED);
        uint8_t flags = __atomic_load_n(&time->flags, __ATOMIC_RELAXED);
        uint64_t tsc = cycles();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (version != __atomic_load_n(&time->version, __ATOMIC_RELAXED)) continue;
        if (!(flags & RELIEFNT_PVCLOCK_STABLE) || !mult || tsc < base_tsc ||
            shift <= -64 || shift >= 64)
            return false;
        uint64_t delta = tsc - base_tsc;
        if (shift < 0) {
            delta >>= -shift;
        } else {
            if (delta > (UINT64_MAX >> shift)) return false;
            delta <<= shift;
        }
        uint64_t ns = (uint64_t)(((__uint128_t)delta * mult) >> 32);
        if (ns > UINT64_MAX - base_ns) return false;
        *out = base_ns + ns;
        return true;
    }
    return false;
}

#endif
