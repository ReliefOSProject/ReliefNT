/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/spinlock.h>
#include <reliefnt/sched.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/time.h>
#include <reliefnt/mm.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall_internal.h>
#include <reliefos/system_abi.h>
#include <linux/futex.h>
#include <linux/errno.h>
#include <linux/time.h>
#include "futex.h"
#include <linux/init.h>

/** @brief Record a completed physical-alias store when the cache is present.
 * @param physical Aligned frame pinned by the execution-owned user mapping.
 * The optional cache implementation serializes dirty state without transferring
 * ownership; this caller invokes it only after the successful store.
 */
extern void page_cache_note_write(uint64_t physical) __attribute__((weak));

#define FUTEX_HASH_SIZE 256
static struct futex_hash_bucket futex_queues[FUTEX_HASH_SIZE];

static int __init futex_init(void)
{
    for (unsigned int i = 0; i < FUTEX_HASH_SIZE; ++i) {
        spin_lock_init(&futex_queues[i].lock);
        plist_head_init(&futex_queues[i].chain);
    }
    return 0;
}
core_initcall(futex_init);

/* A shared frame stays in one bucket so swap can check it without a global
 * waiter walk. Private keys include the byte offset to distribute hot pages. */
struct futex_hash_bucket *futex_hash(const union futex_key *key)
{
    u64 value = key->both.word >> 12;
    if (key->both.ptr) value ^= (key->both.ptr >> 12) + (key->both.offset >> 2);
    return &futex_queues[(value * 11400714819323198485ULL) >> 56];
}

/** @brief Prepare one bounded futex input before taking a bucket lock.
 * @param address User operand. @param length Validated operand size.
 * @param write_access True when the operation modifies the operand.
 * @return Zero, a syscall contention marker, or EFAULT for inaccessible input.
 * The syscall caller owns the outer writer and no futex spinlock here.
 */
int futex_prepare_user(uint64_t address, uint64_t length, bool write_access)
{
    int ret = swap_prepare_user_range(sched_current_task(), address, length, write_access);
    if (ret == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    return ret < 0 ? -EFAULT : 0;
}

/** @brief Resolve COW and establish the key before taking a bucket lock. */
int get_futex_key(u32 __user *uaddr, unsigned int flags, union futex_key *key, bool write)
{
    unsigned long address = (unsigned long)uaddr;
    if (address & 3) return -EINVAL;
    int ret = futex_prepare_user(address, sizeof(*uaddr), write);
    if (ret) return ret;
    if (!user_range_ok(address, 4) || (write && !user_range_writable(address, 4))) return -EFAULT;
    struct mm_struct *mm = sched_task_as(sched_current_task());
    if (flags & FUTEX_PRIVATE_FLAG) {
        *key = futex_key_init(mm->cr3, address);
    } else {
        unsigned long page = address_space_user_page_phys(mm, address);
        if (!page) return -EFAULT;
        *key = futex_key_init(0, page + (address & 4095));
    }
    return 0;
}

bool futex_swap_pinned(uint64_t physical)
{
    union futex_key key = futex_key_init(0, physical);
    struct futex_hash_bucket *hb = futex_hash(&key);
    struct futex_q *q;
    bool pinned = false;
    unsigned long flags;
    spin_lock_irqsave(&hb->lock, flags);
    plist_for_each_entry(q, &hb->chain, list) {
        if (!q->key.both.ptr && q->key.both.word == key.both.word) {
            pinned = true;
            break;
        }
    }
    spin_unlock_irqrestore(&hb->lock, flags);
    return pinned;
}

bool futex_queue_conflicts_locked(struct futex_hash_bucket *hb, const union futex_key *key, bool pi)
{
    struct futex_q *q;
    plist_for_each_entry(q, &hb->chain, list)
        if (futex_match(&q->key, key) && !!q->pi_state != pi) return true;
    return false;
}

/** @copydoc futex_timeout_read */
int futex_timeout_read(uint64_t address, uint32_t operation,
                       struct task_futex_timeout *out)
{
    *out = (struct task_futex_timeout){0};
    if (!address) return 0;
    int prep = futex_prepare_user(address, sizeof(struct linux_timespec), false);
    if (prep) return prep;
    if (!user_range_ok(address, sizeof(struct linux_timespec))) return -EFAULT;
    struct linux_timespec ts = *(const struct linux_timespec *)(uintptr_t)address;
    if (ts.tv_sec < 0 || (uint64_t)ts.tv_nsec >= RELIEFNT_NSEC_PER_SEC) return -EINVAL;
    uint64_t ns = time_timespec_ns(ts.tv_sec, ts.tv_nsec);
    int32_t clock = (operation & FUTEX_CLOCK_REALTIME) ?
        LINUX_CLOCK_REALTIME : LINUX_CLOCK_MONOTONIC;
    if ((operation & FUTEX_CMD_MASK) == FUTEX_WAIT) {
        struct linux_timespec now;
        clock = LINUX_CLOCK_MONOTONIC;
        int ret = time_clock_get(clock, &now);
        if (ret) return ret;
        uint64_t start = time_timespec_ns(now.tv_sec, now.tv_nsec);
        ns = ns > INT64_MAX - start ? INT64_MAX : start + ns;
    }
    *out = (struct task_futex_timeout){.ns = ns, .clock = clock, .armed = true};
    return 0;
}

/** @copydoc futex_timeout_left */
uint64_t futex_timeout_left(const struct task_futex_timeout *timeout)
{
    if (!timeout->armed) return UINT64_MAX;
    struct linux_timespec now;
    /* Only the two always available kernel clocks can be retained here. */
    if (time_clock_get(timeout->clock, &now)) return 1;
    uint64_t current = time_timespec_ns(now.tv_sec, now.tv_nsec);
    return current < timeout->ns ? timeout->ns - current : 0;
}

/** @copydoc futex_timeout_park */
void futex_timeout_park(const struct task_futex_timeout *timeout, uint64_t left)
{
    if (!timeout->armed) {
        sched_block_current();
        return;
    }
    const uint64_t tick_ns = RELIEFNT_NSEC_PER_SEC / RELIEFNT_TICK_HZ;
    /* Recheck after one tick for realtime so a wall-clock step cannot extend
     * an absolute wait until its old wall-clock-to-tick projection expires. */
    uint64_t delay = timeout->clock == LINUX_CLOCK_REALTIME ? 1 :
        left / tick_ns + (left % tick_ns != 0);
    uint64_t tick = time_ticks();
    sched_sleep_current_until(delay > UINT64_MAX - tick ? UINT64_MAX : tick + delay);
}

/** @brief Resolve a writable aligned futex word through actual direct-map coverage.
 * @param task Stable target task. @param address Aligned user virtual address.
 * @return Borrowed mapped word or NULL when inaccessible; no ownership transfer.
 */
static uint32_t *task_word(struct task_struct *task, uint64_t address)
{
    if (address < RELIEFNT_USER_BASE || (address & 3) || address >= RELIEFNT_USER_TOP) return NULL;
    if (!address_space_user_page_writable(sched_task_as(task), address) &&
        !address_space_handle_cow_fault(sched_task_as(task), address)) return NULL;
    uint64_t phys = address_space_user_page_phys(sched_task_as(task), address);
    return phys ? mm_phys_to_virt(phys + (address & 4095)) : NULL;
}

/** @brief Read validated user bytes through mapped physical aliases.
 * @param task Stable target task. @param address First user byte.
 * @param out Caller-owned writable destination. @param size Number of bytes.
 * @return True after all bytes copy, false on an inaccessible page or alias.
 */
static bool task_read(struct task_struct *task, uint64_t address, void *out, uint32_t size)
{
    if (address < RELIEFNT_USER_BASE || address >= RELIEFNT_USER_TOP || size > RELIEFNT_USER_TOP - address) return false;
    for (uint32_t i = 0; i < size;) {
        if (!address_space_user_page_readable(sched_task_as(task), address + i)) return false;
        uint64_t phys = address_space_user_page_phys(sched_task_as(task), address + i);
        if (!phys) return false;
        uint32_t offset = (uint32_t)((address + i) & 4095);
        uint32_t count = 4096 - offset;
        if (count > size - i) count = size - i;
        const uint8_t *source = mm_phys_to_virt(phys + offset);
        if (!source) return false;
        for (uint32_t j = 0; j < count; ++j) ((uint8_t *)out)[i + j] = source[j];
        i += count;
    }
    return true;
}

static void owner_died(struct task_struct *task, uint64_t address, bool pending, bool pi)
{
    uint32_t *word = task_word(task, address);
    if (!word) return;
    if (pi) {
        futex_pi_robust_exit(task, address, word);
        return;
    }
    uint32_t value = __atomic_load_n(word, __ATOMIC_SEQ_CST);
    if (pending && !(value & FUTEX_TID_MASK)) {
        uint64_t key = address_space_user_page_phys(sched_task_as(task), address) + (address & 4095);
        futex_wake_key(&(union futex_key){.both = {0, key & ~4095ULL, key & 4095U}}, 1, FUTEX_BITSET_MATCH_ANY);
        return;
    }
    while ((value & FUTEX_TID_MASK) == futex_task_tid(task)) {
        uint32_t replacement = (value & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
        if (__atomic_compare_exchange_n(word, &value, replacement, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            if (page_cache_note_write)
                page_cache_note_write(address_space_user_page_phys(sched_task_as(task),address));
            if (value & FUTEX_WAITERS) {
                uint64_t key = address_space_user_page_phys(sched_task_as(task), address) + (address & 4095);
                futex_wake_key(&(union futex_key){.both = {0, key & ~4095ULL, key & 4095U}}, 1, FUTEX_BITSET_MATCH_ANY);
            }
            return;
        }
    }
}

static void robust_exit(struct task_struct *task)
{
    struct robust_list_head head;
    if (!task_read(task, task->robust_list, &head, sizeof(head))) return;
    uint64_t pending = (uintptr_t)head.list_op_pending & ~1ULL;
    uint64_t entry = (uintptr_t)head.list.next;
    for (uint32_t limit = 0; limit < 2048 && (entry & ~1ULL) != task->robust_list; ++limit) {
        uint64_t next, address = entry & ~1ULL;
        if (!task_read(task, address, &next, sizeof(next))) break;
        if (address != pending) owner_died(task, address + head.futex_offset, false, (entry & 1) != 0);
        entry = next;
    }
    if (pending) owner_died(task, pending + head.futex_offset, true, ((uintptr_t)head.list_op_pending & 1) != 0);
    task->robust_list = 0;
}

/**
 * @brief Clear a registered TID like Linux put_user, including unaligned words.
 * @param task Stable exiting task. @param address User address of the word.
 * @return True after clearing the complete word; false if any page is inaccessible.
 * The write can cross physical pages; futex alignment constrains the subsequent
 * wake operation, not this write. Invalid or read-only pointers are ignored.
 */
static bool clear_registered_tid(struct task_struct *task, uint64_t address)
{
    if (address < RELIEFNT_USER_BASE || address > RELIEFNT_USER_TOP - 4) return false;
    struct mm_struct *as = sched_task_as(task);
    for (uint64_t page = address & ~4095ULL; page <= ((address + 3) & ~4095ULL); page += 4096) {
        if (!address_space_user_page_writable(as, page) && !address_space_handle_cow_fault(as, page))
            return false;
        uint64_t physical = address_space_user_page_phys(as, page);
        if (!physical || !mm_phys_to_virt(physical)) return false;
    }
    if (!(address & 3)) {
        uint32_t *word = task_word(task, address);
        if (!word) return false;
        __atomic_store_n(word, 0, __ATOMIC_SEQ_CST);
        if (page_cache_note_write) page_cache_note_write(address_space_user_page_phys(as,address));
    } else {
        for (unsigned i = 0; i < 4; ++i) {
            uint64_t phys = address_space_user_page_phys(as, address + i);
            uint8_t *mapped = mm_phys_to_virt(phys + ((address + i) & 4095));
            if (!mapped) return false;
            *mapped = 0;
            if (page_cache_note_write) page_cache_note_write(phys);
        }
    }
    return true;
}

void futex_exit_release(struct task_struct *task)
{
    WRITE_ONCE(task->futex_state, FUTEX_STATE_EXITING);
    robust_exit(task);
    /* mm_release only signals a clear_child_tid while another mm user exists. */
    bool cleared = task->shared_mm && task->shared_mm->references > 1 &&
        clear_registered_tid(task, task->clear_child_tid);
    futex_cancel_wait(task);
    exit_pi_state_list(task);
    WRITE_ONCE(task->futex_state, FUTEX_STATE_DEAD);
    if (cleared && !(task->clear_child_tid & 3)) {
        uint64_t key = address_space_user_page_phys(sched_task_as(task), task->clear_child_tid) +
            (task->clear_child_tid & 4095);
        futex_wake_key(&(union futex_key){.both = {0, key & ~4095ULL, key & 4095U}}, 1, FUTEX_BITSET_MATCH_ANY);
    }
    task->clear_child_tid = 0;
}

void futex_exec_release(struct task_struct *task)
{
    futex_exit_release(task);
    WRITE_ONCE(task->futex_state, FUTEX_STATE_OK);
}

enum futex_exit_phase {
    FUTEX_EXIT_INIT, FUTEX_EXIT_HEAD, FUTEX_EXIT_NODE, FUTEX_EXIT_WORD,
    FUTEX_EXIT_PENDING, FUTEX_EXIT_CLEAR, FUTEX_EXIT_COMPLETE,
};

/** @brief Prepare a bounded exiting-MM operand without holding a hash bucket lock.
 * @param task Retained target. @param address User address. @param size Bytes.
 * @param writing True for an owner/TID update. @return Zero, contention, or
 * negative terminal access error. The cleanup scope ends before return.
 */
static int futex_exit_prepare(struct task_struct *task, uint64_t address, uint64_t size, bool writing)
{
    int rc = swap_prepare_user_cleanup(task, address, size, writing);
    if (rc == SWAP_STORAGE_CONTENDED || rc == -EDEADLK) return rc;
    return rc < 0 ? -EFAULT : 0;
}

/** @brief Advance one no-allocation robust-list or clear-TID cleanup step.
 * @param task Unreleased task retaining its actual root and private cursor.
 * @return One when complete, zero for bounded progress, or prerequisite wait.
 * Permanent malformed/inaccessible operands end their portion without retry;
 * no futex spinlock or borrowed user alias spans page-in or a scheduling gate.
 */
int futex_task_exit_step(struct task_struct *task)
{
    if (!task) return 1;
    struct futex_exit_cursor *cursor = sched_futex_exit_cursor(task);
    struct mm_struct *as = sched_task_as(task);
    if (!cursor || !as) return -EINVAL;
    if (cursor->phase == FUTEX_EXIT_COMPLETE) return 1;
    uint64_t generation = mm_context_generation_existing(as);
    if (cursor->phase == FUTEX_EXIT_INIT) {
        WRITE_ONCE(task->futex_state, FUTEX_STATE_EXITING);
        cursor->root = as->cr3;
        cursor->generation = generation;
        cursor->head = task->robust_list;
        cursor->phase = cursor->head ? FUTEX_EXIT_HEAD : FUTEX_EXIT_CLEAR;
    } else if (cursor->root != as->cr3 ||
               (cursor->generation && cursor->generation != generation)) {
        /* Never follow saved user values into a replacement MM. */
        task->robust_list = task->clear_child_tid = 0;
        futex_cancel_wait(task);
        exit_pi_state_list(task);
        WRITE_ONCE(task->futex_state, FUTEX_STATE_DEAD);
        cursor->phase = FUTEX_EXIT_COMPLETE;
        return 1;
    } else if (!cursor->generation && generation) {
        /* The still-owned root acquired its first context between steps. */
        cursor->generation = generation;
    }
    if (cursor->phase == FUTEX_EXIT_HEAD) {
        struct robust_list_head head;
        int rc = futex_exit_prepare(task, cursor->head, sizeof(head), false);
        if (rc == SWAP_STORAGE_CONTENDED || rc == -EDEADLK) return rc;
        if (rc || !task_read(task, cursor->head, &head, sizeof(head))) {
            task->robust_list = 0; cursor->phase = FUTEX_EXIT_CLEAR; return 0;
        }
        cursor->entry = (uintptr_t)head.list.next;
        cursor->offset = head.futex_offset;
        cursor->pending = (uintptr_t)head.list_op_pending & ~1ULL;
        cursor->pending_pi = ((uintptr_t)head.list_op_pending & 1) != 0;
        cursor->phase = FUTEX_EXIT_NODE;
        return 0;
    }
    if (cursor->phase == FUTEX_EXIT_NODE) {
        if (cursor->count >= ROBUST_LIST_LIMIT || (cursor->entry & ~1ULL) == cursor->head) {
            cursor->phase = FUTEX_EXIT_PENDING; return 0;
        }
        uint64_t address = cursor->entry & ~1ULL;
        int rc = futex_exit_prepare(task, address, sizeof(cursor->next), false);
        if (rc == SWAP_STORAGE_CONTENDED || rc == -EDEADLK) return rc;
        if (rc || !task_read(task, address, &cursor->next, sizeof(cursor->next))) {
            cursor->phase = FUTEX_EXIT_PENDING; return 0;
        }
        cursor->phase = FUTEX_EXIT_WORD;
        return 0;
    }
    if (cursor->phase == FUTEX_EXIT_WORD) {
        uint64_t address = cursor->entry & ~1ULL;
        if (address != cursor->pending) {
            uint64_t word = address + cursor->offset;
            int rc = futex_exit_prepare(task, word, sizeof(uint32_t), true);
            if (rc == SWAP_STORAGE_CONTENDED || rc == -EDEADLK) return rc;
            if (!rc) owner_died(task, word, false, (cursor->entry & 1) != 0);
        }
        cursor->entry = cursor->next;
        ++cursor->count;
        cursor->phase = FUTEX_EXIT_NODE;
        return 0;
    }
    if (cursor->phase == FUTEX_EXIT_PENDING) {
        if (cursor->pending) {
            uint64_t word = cursor->pending + cursor->offset;
            int rc = futex_exit_prepare(task, word, sizeof(uint32_t), true);
            if (rc == SWAP_STORAGE_CONTENDED || rc == -EDEADLK) return rc;
            if (!rc) owner_died(task, word, true, cursor->pending_pi);
        }
        task->robust_list = 0;
        cursor->phase = FUTEX_EXIT_CLEAR;
        return 0;
    }
    if (cursor->phase == FUTEX_EXIT_CLEAR) {
        bool cleared = false;
        if (task->shared_mm && task->shared_mm->references > 1 && task->clear_child_tid) {
            int rc = futex_exit_prepare(task, task->clear_child_tid, 4, true);
            if (rc == SWAP_STORAGE_CONTENDED || rc == -EDEADLK) return rc;
            if (!rc) cleared = clear_registered_tid(task, task->clear_child_tid);
        }
        futex_cancel_wait(task);
        exit_pi_state_list(task);
        WRITE_ONCE(task->futex_state, FUTEX_STATE_DEAD);
        if (cleared && !(task->clear_child_tid & 3)) {
            uint64_t key = address_space_user_page_phys(as, task->clear_child_tid) +
                (task->clear_child_tid & 4095);
            futex_wake_key(&(union futex_key){.both = {0, key & ~4095ULL, key & 4095U}}, 1, FUTEX_BITSET_MATCH_ANY);
        }
        task->clear_child_tid = 0;
        cursor->phase = FUTEX_EXIT_COMPLETE;
        return 1;
    }
    return -EINVAL;
}
