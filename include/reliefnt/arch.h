/*
 * ReliefOS architecture interface: declares CPU and user-mode transitions.
 * Provides the architecture-neutral hooks used by scheduler and kernel code.
 */
#ifndef RELIEFNT_ARCH_H
#define RELIEFNT_ARCH_H

#include <reliefnt/trap.h>
#include <reliefnt/types.h>

#define RELIEFNT_KERNEL_CS 0x08
#define RELIEFNT_KERNEL_DS 0x10
#define RELIEFNT_USER_DS 0x1b
#define RELIEFNT_USER_CS 0x23

/* Linux TASK_SIZE_MAX for our four-level paging configuration. A TLS base
 * need not name a mapped page; RELIEFNT_USER_TOP is not the architectural limit. */
#define RELIEFNT_USER_TLS_LIMIT ((1ULL << 47) - 4096)

/**
 * @brief Initialize architecture-specific processor state at early boot.
 */
void arch_init(void);
/**
 * @brief Install GDT/TSS and user page tables so ring-3 code can run; kernel_stack_top becomes the ring-0 stack used when an interrupt arrives.
 */
void arch_userland_init(void *kernel_stack_top);
/** Initialize architecture tables on an application processor. */
void arch_ap_init(uint32_t cpu_index, void *kernel_stack_top);
struct reliefnt_pvclock_time;
/** @brief Register the local architecture scheduler clock if supported.
 * @param cpu Current logical CPU, after CPU identification and mappings are ready.
 * @param shared Optional BSP record in lifetime-pinned, user-read-only vvar RAM;
 * other CPUs pass NULL and use their private clock records.
 * Called during IRQ-disabled CPU bring-up, before this CPU accesses the clock.
 */
void arch_sched_clock_init_cpu(uint32_t cpu, struct reliefnt_pvclock_time *shared);
/** @brief Read an architecture clock suitable for cross-CPU scheduling.
 * @param out Receives elapsed microseconds in the clock's own epoch on success.
 * @return True for a stable sample. False leaves the output untouched.
 * Caller holds local IRQs disabled. Optional clock hook; no I/O, allocation or wait.
 */
bool arch_sched_clock_us(uint64_t *out) __attribute__((weak));
/** @brief Check for the integer CRC32C instruction on the executing CPU.
 * @return True when the captured CPU feature record advertises it.
 * Callers must not schedule between testing the feature and using it. No FPU
 * state, I/O, allocation or wait; false before CPU inventory is initialized.
 */
bool arch_cpu_has_crc32c(void);
void arch_set_user_fs(uint64_t base);
uint64_t arch_get_user_fs(void);
struct task;
/** @brief Save the executing user's GS selector and base unless edited while stopped.
 * @param task Current CPU's live user context, with interrupts disabled.
 */
void arch_capture_user_gs(struct task *task);
/** @brief Load a reserved task's GS state without touching syscall scratch MSRs.
 * @param task Task selected on this CPU with interrupts disabled.
 */
void arch_restore_user_gs(struct task *task);
/**
 * @brief Enable x87/SSE and the supported AVX XSAVE subset, then capture the
 * default FPU state used for new tasks.
 */
void arch_fpu_init(void);
/**
 * @brief Reset a task's FPU save area to the boot-time default state.
 */
void arch_fpu_task_init(void *state);
/**
 * @brief Store the current x87/SSE state into a task's save area before switching away.
 */
void arch_fpu_save(void *state);
/**
 * @brief Reload x87/SSE state from a task's save area when switching back to it.
 */
void arch_fpu_restore(const void *state);
/**
 * @brief Return the active user FPU image size.
 * @return 512 for FXSAVE, 576 for x87/SSE XSAVE, or 832 with AVX state.
 */
uint32_t arch_fpu_state_size(void);
/**
 * @brief Return the active XSAVE feature mask used for user state.
 * @return XCR0-compatible mask (zero when the legacy FXSAVE path is active).
 */
uint64_t arch_fpu_xstate_mask(void);

/** @brief Return the hardware MXCSR bits permitted in user FPU images. */
uint32_t arch_fpu_mxcsr_mask(void);
/** @brief Enable per-task debug register handling in user entry and return. */
void arch_user_debug_enable(void) __attribute__((weak));
/** @brief Restore hardware breakpoints for the reserved task on user return. */
void arch_user_debug_restore(void);
/** @brief Read and clear this CPU's hardware debug exception status.
 * @return The original x86 DR6 value. Called only by the user #DB entry.
 */
uint64_t arch_user_debug_status(void) __attribute__((weak));
/** Run a bounded kernel callback on a scheduler-owned alternate ring-0 stack. */
void arch_call_on_stack(void *stack_top, void (*callback)(void *), void *argument);
/**
 * @brief Remap the PIC and start the PIT timer so IRQ0/1/12 can fire.
 */
void irq_init(void);
/**
 * @brief Mask every legacy PIC input until irq_init() programs the controllers.
 */
void irq_mask_legacy_pic(void);
/**
 * @brief Allow kernel_irq_restore() to re-enable interrupts after boot setup.
 *
 * Boot code may temporarily observe an enabled firmware flag while the IDT,
 * scheduler and task table are still being assembled.  Restoring that flag
 * before the first user task is published can deliver a timer IRQ into an
 * incomplete scheduling frame.
 */
void irq_allow_restore(void);
/**
 * @brief Jump to user-mode code at entry with user_stack as the initial stack; never returns.
 */
__attribute__((noreturn)) void arch_enter_user(uint64_t entry, uint64_t user_stack);
/**
 * @brief Load cr3 as the page table and resume user mode from the saved trap frame; never returns.
 */
__attribute__((noreturn)) void arch_enter_user_frame(struct trap_frame *frame, uint64_t cr3);

#endif
