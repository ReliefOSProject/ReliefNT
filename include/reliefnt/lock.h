/*
 * Recursive execution ownership and admission of concurrent readers.
 */
#ifndef RELIEFNT_LOCK_H
#define RELIEFNT_LOCK_H

#include <reliefnt/types.h>

/**
 * @brief Acquire recursive execution ownership with FIFO admission and local IRQs masked.
 * @param flags Optional writable original IRQ-state output, paired with the matching unlock.
 * @par Context
 * Boot/task context; recursion is valid only in the same execution context. Spins without scheduling, polls membarrier rendezvous, and excludes execution readers. Never hold across a scheduler wait; release every recursion level on the same context.
 */
void kernel_execution_lock_irqsave(uint64_t *flags);
/**
 * @brief Release one recursive execution ownership level.
 * @param flags IRQ state returned by the matching lock call; the outermost
 * release restores the transaction's original IRQ state, including after resume.
 * @return None. The caller must be the current owner.
 */
void kernel_execution_unlock_irqrestore(uint64_t flags);
/** @brief Check whether the current context owns the outer writer exactly once.
 * @return True only at depth one. This does not inspect unrelated spinlocks;
 * callers must prove their own lock ordering before entering synchronous I/O.
 */
bool kernel_execution_is_outermost(void);
/** @brief Test local non-schedulable plain-spinlock or execution-writer scopes.
 * @return True while a critical section prohibits kernel-thread switching.
 * IRQ-safe snapshot; the caller also requires enabled interrupted/task IRQs.
 * irqsave locks and reader transactions remain protected by their masked IRQs.
 */
bool kernel_preempt_disabled(void);

/** Token for one outer execution transaction suspended around a waitable task phase. */
struct kernel_execution_suspend_token {
    uint64_t original_irq_flags;
    uint64_t wait_irq_flags;
    uint64_t wait_exit_irq_flags;
    uint32_t suspended_cpu;
    uint32_t active;
};

/**
 * @brief Release only an outermost execution owner while preserving its final IRQ restore state.
 * @param token Zero-initialized storage receiving the transaction, owner CPU and IRQ states.
 * @return 0 when suspended, -22 for bad input, -1 without current ownership, or -35 for
 * nested ownership. Errors restore the pre-call IRQ state and do not change ownership.
 */
int kernel_execution_suspend_irqrestore(struct kernel_execution_suspend_token *token);
/**
 * @brief Reacquire a suspended execution transaction without enabling IRQs under ownership.
 * @param token Active suspension token; successful resume consumes it.
 * @return 0 with execution ownership restored, -22 for an inactive token, or -35 if
 * the current context already has execution ownership. Failure preserves the active token.
 */
int kernel_execution_resume_irqsave(struct kernel_execution_suspend_token *token);

/** @brief Try a private-memory transaction without nesting or upgrade.
 * @param flags Optional writable original IRQ-state output for matching unlock.
 * @return True if held, false with no lock and original IRQ state restored.
 * Task/fault context; no scheduling or transfer of reader ownership. */
bool kernel_execution_try_read_lock_irqsave(uint64_t *flags);
/** @brief Release a successful private-memory reader and restore local IRQs.
 * @param flags IRQ state returned by matching successful reader admission.
 * The same context owns the reader; no scheduling or allocation. */
void kernel_execution_read_unlock_irqrestore(uint64_t flags);

#endif
