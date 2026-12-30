/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/srcu.h>
#include <linux/export.h>

int init_srcu_struct(struct srcu_struct *ssp)
{
    ssp->srcu_idx = 0;
    ssp->srcu_lock_nesting[0] = ssp->srcu_lock_nesting[1] = 0;
    mutex_init(&ssp->srcu_gp_mutex);
    init_waitqueue_head(&ssp->srcu_wq);
    return 0;
}
EXPORT_SYMBOL_GPL(init_srcu_struct);

void cleanup_srcu_struct(struct srcu_struct *ssp)
{
    mutex_destroy(&ssp->srcu_gp_mutex);
}
EXPORT_SYMBOL_GPL(cleanup_srcu_struct);

void srcu_read_unlock(struct srcu_struct *ssp, int idx)
{
    if (!__atomic_sub_fetch(&ssp->srcu_lock_nesting[idx], 1, __ATOMIC_SEQ_CST) &&
        (__atomic_load_n(&ssp->srcu_idx, __ATOMIC_SEQ_CST) & 1) != (unsigned int)idx)
        wake_up_all(&ssp->srcu_wq);
}
EXPORT_SYMBOL_GPL(srcu_read_unlock);

/** @brief Enter a sleepable read-side critical section and return its unlock token.
 *
 * Recheck the full sequence after joining a reader bank. A concurrent flip
 * either observes the increment or forces a retry before the first dereference.
 */
int srcu_read_lock(struct srcu_struct *ssp)
{
    for (;;) {
        unsigned long seq = __atomic_load_n(&ssp->srcu_idx, __ATOMIC_SEQ_CST);
        int idx = seq & 1;
        __atomic_add_fetch(&ssp->srcu_lock_nesting[idx], 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&ssp->srcu_idx, __ATOMIC_SEQ_CST) == seq)
            return idx;
        srcu_read_unlock(ssp, idx);
    }
}
EXPORT_SYMBOL_GPL(srcu_read_lock);

/** @brief Wait for readers admitted before this grace period, allowing new readers. */
void synchronize_srcu(struct srcu_struct *ssp)
{
    mutex_lock(&ssp->srcu_gp_mutex);
    int idx = __atomic_fetch_add(&ssp->srcu_idx, 1, __ATOMIC_SEQ_CST) & 1;
    wait_event(ssp->srcu_wq, !__atomic_load_n(&ssp->srcu_lock_nesting[idx], __ATOMIC_SEQ_CST));
    mutex_unlock(&ssp->srcu_gp_mutex);
}
EXPORT_SYMBOL_GPL(synchronize_srcu);

void synchronize_srcu_expedited(struct srcu_struct *ssp)
{
    synchronize_srcu(ssp);
}
EXPORT_SYMBOL_GPL(synchronize_srcu_expedited);
