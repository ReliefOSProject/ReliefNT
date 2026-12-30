/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ASM_BARRIER_H
#define RELIEFNT_ASM_BARRIER_H

/* x86-64 UC MMIO and non-temporal accesses require hardware fences.
 * Coherent DMA in write-back memory already preserves load/load and
 * store/store ordering. The compiler must still observe those boundaries. */
#define mb() __asm__ volatile("mfence" ::: "memory")
#define rmb() __asm__ volatile("lfence" ::: "memory")
#define wmb() __asm__ volatile("sfence" ::: "memory")
#define dma_mb() mb()
#define dma_rmb() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define dma_wmb() __atomic_thread_fence(__ATOMIC_RELEASE)
#endif
