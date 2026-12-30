/* Linux x86-64 vDSO mapping; private kernel interface, not exported UAPI. */
#ifndef RELIEFNT_VDSO_H
#define RELIEFNT_VDSO_H

#include <reliefnt/types.h>

struct task_struct;
struct reliefnt_pvclock_time;

/** @brief Prepare vvar for an optionally registered BSP paravirtual clock.
 * @return Record in a zeroed, permanently pinned page, or NULL on allocation
 * failure. Call once during BSP initialization with no exec or IRQ readers.
 * An allocation failure leaves the existing lazy vDSO initialization usable.
 */
struct reliefnt_pvclock_time *vdso_prepare_boot_clock(void);

/** Map the embedded vDSO and shared read-only time page into a new user mm.
 * Caller holds userland_loader_lock and execution ownership for task. On
 * success, ehdr receives the ELF header's user address. On failure, the task
 * gains no VMA or physical-page reference and ehdr remains zero.
 */
int vdso_map_task(struct task_struct *task, uint64_t *ehdr);

#endif
