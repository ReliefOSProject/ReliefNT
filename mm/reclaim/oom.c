/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/lock.h>
#include <reliefnt/memcg.h>
#include <reliefnt/console.h>
#include <reliefnt/memory_pressure.h>
#include <reliefnt/memory_stats.h>
#include <reliefnt/mm.h>
#include <reliefnt/paging.h>
#include <reliefnt/sched.h>
#include <reliefnt/signal.h>
#include <reliefnt/swap.h>
#include <linux/capability.h>
#include <linux/errno.h>

extern void memory_event_add(enum memory_event, uint64_t) __attribute__((weak));

/** @brief Identify tasks that cannot serve as an OOM victim.
 * @param task Execution-owned task, nullable. @return True for protected tasks.
 */
static bool oom_protected(const struct task_struct *task)
{
    if (!task || !task->pid || task->pid == 1 || task->kind != TASK_KIND_USER ||
        (task->flags & TASK_FLAG_SERVICE)) return true;
    int adjustment;
    sched_oom_policy_get(task, &adjustment, NULL);
    return adjustment == -1000;
}

/** @brief Detect vfork participants whose MM lifetime has special ordering.
 * @param task Execution-owned task, nullable. @return True for either participant.
 */
static bool oom_vfork(const struct task_struct *task)
{ return task && (task->vfork_parent || task->vfork_child); }

/** @brief Obtain RAM plus swap capacity used to normalize MM scores.
 * @return Saturated nonzero page count; no memory or area ownership changes.
 */
static uint64_t oom_total_pages(void)
{
    struct swap_stats swap; swap_get_stats(&swap);
    uint64_t total = mm_total_memory_kib() / 4;
    if (swap.total > UINT64_MAX - total) total = UINT64_MAX;
    else total += swap.total;
    const uint64_t limit = 0x7fffffffffffffffULL / 2000;
    return total > limit ? limit : total ? total : 1;
}

/** @brief Compare one root's owned resident and nonresident pages plus adjustment.
 * @param task Execution-owned user task. @param resident Owned RAM leaf count.
 * @return Signed badness including the root's swap and task adjustment.
 */
static int64_t oom_badness(struct task_struct *task, uint64_t resident)
{
    struct mm_struct *as = sched_task_as(task);
    uint64_t total = oom_total_pages();
    uint64_t pages = resident, swapped = mm_swap_count_existing(as);
    const uint64_t limit = 0x7fffffffffffffffULL / 2;
    pages = pages > limit || swapped > limit - pages ? limit : pages + swapped;
    int adjustment; sched_oom_policy_get(task, &adjustment, NULL);
    int64_t bias = (int64_t)(total / 1000) * adjustment;
    return (int64_t)pages + bias;
}

/** @brief Return a normalized score from owned RAM and swap for one task.
 * @param task User task and MM pinned by the execution owner, nullable.
 * @return Score 0..1000, or -ESRCH for an invalid or released task. This
 * synchronous query walks page tables; the bounded selector does not call it.
 */
int oom_score_for_task(struct task_struct *task)
{
    if (!task || task->kind != TASK_KIND_USER || !task->pid ||
        (task->flags & TASK_FLAG_RESOURCES_RELEASED)) return -ESRCH;
    if (oom_protected(task) || oom_vfork(task)) return 0;
    int64_t badness = oom_badness(task, address_space_user_resident_kib(sched_task_as(task)) / 4);
    if (badness <= 0) return 0;
    uint64_t total = oom_total_pages();
    if ((uint64_t)badness >= total) return 1000;
    return (int)((uint64_t)badness * 1000 / total);
}

/** @brief Compute min(value * 1000 / total, 2000) without wide division.
 * @param value Unsigned magnitude. @param total Nonzero page capacity.
 * @return Truncated ratio, capped at 2000. No allocation or state changes.
 */
static uint32_t oom_scaled_ratio(uint64_t value, uint64_t total)
{
    uint64_t whole = value / total, add = value % total, remainder = 0;
    if (whole >= 2) return 2000;
    uint32_t fraction = 0;
    for (unsigned bit = 512; bit; bit >>= 1) {
        fraction *= 2;
        if (remainder >= total - remainder) { remainder -= total - remainder; ++fraction; }
        else remainder += remainder;
        if (1000u & bit) {
            if (remainder >= total - add) { remainder -= total - add; ++fraction; }
            else remainder += add;
        }
    }
    return (uint32_t)(whole * 1000) + fraction;
}

/** @brief Compute the proc presentation without changing victim selection.
 * @param task Live user task and root pinned by execution ownership, nullable.
 * @return Standard 0..2000 presentation, or -ESRCH for an invalid/released
 * task. Synchronously walks PTEs; never runs under scheduler_lock or in the
 * bounded selector. DEVICE leaves are excluded and swap counts slot owners.
 */
int oom_proc_score_for_task(struct task_struct *task)
{
    if (!task || task->kind != TASK_KIND_USER || !task->pid ||
        (task->flags & TASK_FLAG_RESOURCES_RELEASED)) return -ESRCH;
    if (oom_protected(task) || oom_vfork(task)) return 0;
    struct swap_stats swap; swap_get_stats(&swap);
    uint64_t total = mm_total_memory_kib() / 4;
    total = swap.total > UINT64_MAX - total ? UINT64_MAX : total + swap.total;
    if (!total) return 0;
    struct mm_struct *as = sched_task_as(task);
    uint64_t pages = address_space_user_resident_kib(as) / 4;
    uint64_t slots = mm_swap_count_existing(as);
    pages = slots > UINT64_MAX - pages ? UINT64_MAX : pages + slots;
    int adjustment; sched_oom_policy_get(task, &adjustment, NULL);
    uint64_t bias = (total / 1000) * (uint32_t)(adjustment < 0 ? -adjustment : adjustment);
    bool negative = adjustment < 0 && bias > pages;
    uint64_t magnitude = negative ? bias - pages : adjustment < 0 ? pages - bias :
                         bias > UINT64_MAX - pages ? UINT64_MAX : pages + bias;
    int32_t ratio = (int32_t)oom_scaled_ratio(magnitude, total);
    int32_t score = 1000 + (negative ? -ratio : ratio);
    if (score <= 0) return 0;
    if (score >= 3000) return 2000;
    return score * 2 / 3;
}

/** @brief Read the target process's inherited OOM adjustment.
 * @param task User task pinned by execution ownership, nullable.
 * @return Adjustment -1000..1000 or -ESRCH for an invalid target.
 */
int oom_adj_get(struct task_struct *task)
{
    if (!task || !task->pid || task->kind != TASK_KIND_USER) return -ESRCH;
    int adjustment; sched_oom_policy_get(task, &adjustment, NULL);
    return adjustment;
}

/** @brief Update an authorized target and applicable MM/group sharers.
 * @param task Target live user task. @param value Adjustment -1000..1000.
 * @param caller Capability-bearing task; both tasks remain execution-pinned.
 * @return Zero or -EINVAL/-ESRCH/-EDEADLK/-EACCES. Sole outer writer required;
 * no task reference transfers and no memory is allocated.
 * Lowering the minimum requires initial user namespace CAP_SYS_RESOURCE.
 */
int oom_adj_set(struct task_struct *task, int value, struct task_struct *caller)
{
    if (value < -1000 || value > 1000) return -EINVAL;
    if (!task || !task->pid || task->kind != TASK_KIND_USER || !caller) return -ESRCH;
    if (!kernel_execution_is_outermost()) return -EDEADLK;
    int minimum; sched_oom_policy_get(task, NULL, &minimum);
    bool privileged = (task_initial_capabilities(caller) & (1ULL << CAP_SYS_RESOURCE)) != 0;
    if (value < minimum && !privileged) return -EACCES;
    uint32_t group = sched_task_tgid(task);
    uint64_t cr3 = sched_task_as(task)->cr3;
    bool share = !task->vfork_parent && cr3 != 0;
    for (uint32_t i = 0;; ++i) {
        struct task_struct *member = sched_task_at(i);
        if (!member) break;
        bool same_group = sched_task_tgid(member) == group;
        bool same_mm = share && member->kind == TASK_KIND_USER && member->pid != 1 &&
                       !member->vfork_parent && sched_task_as(member)->cr3 == cr3;
        if (member != task && !same_group && !same_mm) continue;
        int old_min; sched_oom_policy_get(member, NULL, &old_min);
        sched_oom_policy_set(member, value, privileged ? value : old_min);
    }
    return 0;
}

/* Repeated snapshot invalidation may end one fault with standard ENOMEM.
 * Advancing an unchanged cursor, however large the MM, consumes no retries. */
#define OOM_SNAPSHOT_RESTART_LIMIT 8u
/* Every reference survives scheduling as a PID identity, never a task pointer. */
static struct oom_cursor global_oom;
static uint64_t oom_epoch;

/** @brief Test that a task still owns the same incarnation of a root.
 * @param task Execution-pinned task, nullable. @param cr3 Physical root identity.
 * @param generation Expected private incarnation. @return True on a live match.
 */
static bool oom_same_root(const struct task_struct *task, uint64_t cr3, uint64_t generation)
{
    return task && !(task->flags & TASK_FLAG_RESOURCES_RELEASED) &&
           sched_task_as(task)->cr3 == cr3 &&
           mm_context_generation_existing(sched_task_as(task)) == generation;
}

/** @brief Release a discarded candidate and continue at the next task slot. */
static void oom_candidate_done(struct oom_cursor *cursor)
{
    sched_task_identity_put(cursor->candidate); cursor->candidate = NULL;
    ++cursor->next; cursor->member = 0; cursor->denied = false; cursor->phase = OOM_PICK;
}

/** @brief Drop retained identities and start a fresh selection. */
static void oom_reset(struct oom_cursor *cursor)
{
    sched_task_identity_put(cursor->candidate);
    sched_task_identity_put(cursor->best);
    *cursor = (struct oom_cursor){0};
}

/** @brief Begin a bounded revalidation of every holder of the selected MM.
 * The best PID identity is retained, while the root incarnation is recorded
 * as scalars. After publication, the representative may leave while peers
 * retain the MM; the cursor does not own a task or address-space pointer.
 */
static void oom_begin_final(struct oom_cursor *cursor)
{
    cursor->phase = OOM_FINAL; cursor->member = 0; cursor->denied = false;
    cursor->membership_revision = sched_oom_membership_revision();
}

/** @brief Stop signalling an unsafe MM and wait for already published victims.
 * The existing nonzero victim epoch and retained best identity remain owned.
 */
static void oom_abandon_published(struct oom_cursor *cursor)
{
    cursor->abandon = true; cursor->phase = OOM_WAIT; cursor->member = 0;
    cursor->wait_live = cursor->wait_new = false;
    cursor->membership_revision = sched_oom_membership_revision();
}

/** @brief Advance OOM selection, publication, or real resource-retirement wait.
 * @param budget Maximum task slots or bounded PTE steps, capped at 32.
 * @return -EAGAIN for another batch, -EINPROGRESS for a live victim, -ENOMEM
 * for no victim or repeated snapshot invalidation, or another terminal errno.
 * Eight membership or per-candidate DEVICE restarts bound concurrent churn;
 * ordinary cursor progress does not consume this allowance. After publication,
 * bounded failure retains the root/epoch for safe revalidation and retirement.
 * Caller holds the sole outer writer; only PID and scalar MM identities persist.
 */
static int oom_advance(struct oom_cursor *cursor, const struct cgroup *group, uint32_t budget)
{
    if (!kernel_execution_is_outermost()) return -EDEADLK;
    if (budget > 32) budget = 32;
    while (budget) {
        uint64_t membership = sched_oom_membership_revision();
        if (!cursor->revision_valid) {
            cursor->membership_revision = membership; cursor->revision_valid = true;
        } else if (cursor->membership_revision != membership) {
            if (++cursor->membership_restarts >= OOM_SNAPSHOT_RESTART_LIMIT) {
                if (cursor->sent) {
                    /* The caller may fail, but unmarked peers still belong to
                     * this published root. Resume from a fresh snapshot; only
                     * an actually unsafe holder warrants abandonment. */
                    if (cursor->phase == OOM_WAIT) {
                        cursor->member = 0; cursor->wait_live = cursor->wait_new = false;
                        cursor->membership_revision = membership;
                    } else oom_begin_final(cursor);
                    cursor->membership_restarts = 0;
                } else oom_reset(cursor);
                return -ENOMEM;
            }
            if (!cursor->sent) {
                uint32_t restarts = cursor->membership_restarts;
                oom_reset(cursor); cursor->membership_restarts = restarts;
                cursor->membership_revision = membership; cursor->revision_valid = true;
            } else if (cursor->phase == OOM_WAIT) {
                cursor->member = 0; cursor->wait_live = cursor->wait_new = false;
                cursor->membership_revision = membership;
            } else oom_begin_final(cursor);
        }
        if (cursor->phase == OOM_PICK) {
            struct task_struct *task = sched_task_at(cursor->next); --budget;
            if (!task) {
                if (!cursor->best) { oom_reset(cursor); return -ENOMEM; }
                oom_begin_final(cursor); continue;
            }
            if (oom_protected(task) || oom_vfork(task) || task->state == TASK_EXITED ||
                (group && !cgroup2_memory_task_belongs(task, group)) ||
                (task->flags & TASK_FLAG_RESOURCES_RELEASED) || !sched_task_as(task)->cr3) {
                ++cursor->next; continue;
            }
            uint64_t generation = mm_context_generation_existing(sched_task_as(task));
            if (!generation || sched_task_identity_get_existing(task, &cursor->candidate)) {
                ++cursor->next; continue;
            }
            cursor->candidate_cr3 = sched_task_as(task)->cr3;
            cursor->candidate_generation = generation;
            cursor->count_cursor = RELIEFNT_USER_BASE; cursor->device_pages = 0;
            cursor->device_restarts = 0;
            cursor->device_revision = mm_context_device_revision(sched_task_as(task));
            cursor->member = 0; cursor->denied = false; cursor->phase = OOM_COUNT;
            continue;
        }
        if (cursor->phase == OOM_COUNT) {
            struct task_struct *candidate = sched_task_identity_task(cursor->candidate);
            if (!oom_same_root(candidate, cursor->candidate_cr3, cursor->candidate_generation) ||
                oom_protected(candidate) || oom_vfork(candidate) || candidate->state == TASK_EXITED) {
                oom_candidate_done(cursor); continue;
            }
            struct mm_struct *as = sched_task_as(candidate);
            uint64_t revision = mm_context_device_revision(as);
            if (revision != cursor->device_revision) {
                if (++cursor->device_restarts >= OOM_SNAPSHOT_RESTART_LIMIT) {
                    oom_reset(cursor); return -ENOMEM;
                }
                cursor->count_cursor = RELIEFNT_USER_BASE; cursor->device_pages = 0;
                cursor->device_revision = revision;
            }
            uint64_t page = 0;
            int state = paging_user_pressure_step(as, &cursor->count_cursor, &page);
            --budget;
            if (!state) {
                uint64_t total = as->user_page_count;
                uint64_t resident = total >= cursor->device_pages ? total - cursor->device_pages : 0;
                cursor->candidate_score = oom_badness(candidate, resident);
                cursor->phase = OOM_VERIFY;
            } else if (state == 2 &&
                       (address_space_user_page_flags(as, page) & RELIEFNT_PAGE_DEVICE)) {
                ++cursor->device_pages;
            }
            continue;
        }
        if (cursor->phase == OOM_VERIFY || cursor->phase == OOM_FINAL) {
            bool final = cursor->phase == OOM_FINAL;
            struct pid *identity = final ? cursor->best : cursor->candidate;
            uint64_t cr3 = final ? cursor->best_cr3 : cursor->candidate_cr3;
            uint64_t generation = final ? cursor->best_generation : cursor->candidate_generation;
            struct task_struct *candidate = sched_task_identity_task(identity);
            /* Before publication, the selected task proves eligibility. Once
             * published, root/generation plus a fresh holder scan do so: the
             * representative may already have released its MM reference. */
            if ((!final || !cursor->sent) &&
                (!oom_same_root(candidate, cr3, generation) || oom_protected(candidate) ||
                 oom_vfork(candidate) || candidate->state == TASK_EXITED ||
                 (group && !cgroup2_memory_task_belongs(candidate, group)))) {
                if (final) { oom_reset(cursor); return -EAGAIN; }
                oom_candidate_done(cursor); continue;
            }
            struct task_struct *member = sched_task_at(cursor->member); --budget;
            if (member) {
                ++cursor->member;
                if (oom_same_root(member, cr3, generation) &&
                    (oom_vfork(member) || oom_protected(member)))
                    cursor->denied = true;
                continue;
            }
            if (final) {
                if (cursor->denied && cursor->sent) { oom_abandon_published(cursor); continue; }
                if (cursor->denied) { oom_reset(cursor); return -EAGAIN; }
                if (!cursor->victim_epoch) {
                    cursor->victim_epoch = ++oom_epoch;
                    if (!cursor->victim_epoch) cursor->victim_epoch = ++oom_epoch;
                }
                cursor->phase = OOM_SIGNAL; cursor->member = 0; continue;
            }
            if (!cursor->denied && (!cursor->best || cursor->candidate_score > cursor->best_score)) {
                sched_task_identity_put(cursor->best); cursor->best = cursor->candidate; cursor->candidate = NULL;
                cursor->best_cr3 = cr3; cursor->best_generation = generation; cursor->best_score = cursor->candidate_score;
            }
            oom_candidate_done(cursor);
            continue;
        }
        struct task_struct *member = sched_task_at(cursor->member); --budget;
        if (cursor->phase == OOM_SIGNAL) {
            if (!member) {
                if (!cursor->sent) { oom_reset(cursor); return -EAGAIN; }
                cursor->phase = OOM_WAIT; cursor->member = 0;
                cursor->wait_live = cursor->wait_new = false; continue;
            }
            ++cursor->member;
            if (!oom_same_root(member, cursor->best_cr3, cursor->best_generation)) continue;
            if (oom_vfork(member) || oom_protected(member)) {
                if (!cursor->sent) { oom_reset(cursor); return -EAGAIN; }
                oom_abandon_published(cursor); continue;
            }
            if (member->state == TASK_EXITED ||
                sched_oom_victim_marked(member, cursor->victim_epoch)) continue;
            uint64_t *pending = sched_task_process_pending(member);
            if (!(__atomic_load_n(pending, __ATOMIC_SEQ_CST) & (1ULL << 8))) {
                int rc = kernel_signal_enqueue(member, true, 9, NULL);
                if (rc) {
                    if (!cursor->sent) { oom_reset(cursor); return rc; }
                    oom_abandon_published(cursor); return -EAGAIN;
                }
                if (!cursor->reported) {
                    if (memory_event_add) memory_event_add(MEMORY_EVENT_OOM_KILL, 1);
                    if (cgroup2_memory_report_oom_kill) cgroup2_memory_report_oom_kill(member);
                    console_warn("[memory] oom kill signal published pid=%u\n", member->pid);
                    cursor->reported = true;
                }
            }
            sched_oom_victim_mark(member, cursor->victim_epoch);
            cursor->sent = true;
            sched_wake_fatal(member);
            continue;
        }
        /* The signal itself never counts as reclaimed RAM. */
        if (member) {
            ++cursor->member;
            if (!oom_same_root(member, cursor->best_cr3, cursor->best_generation)) continue;
            if (oom_vfork(member) || oom_protected(member)) cursor->abandon = true;
            /* A process SIGKILL can exit same-group siblings before this scan
             * marked them. Even on abandonment, their CPU/MM must retire. */
            if (sched_oom_victim_marked(member, cursor->victim_epoch) ||
                member->state == TASK_EXITED) cursor->wait_live = true;
            else if (!cursor->abandon) cursor->wait_new = true;
            continue;
        }
        if (!cursor->abandon && cursor->wait_new) {
            cursor->wait_live = cursor->wait_new = false; oom_begin_final(cursor); continue;
        }
        if (!cursor->wait_live) { oom_reset(cursor); return -EAGAIN; }
        cursor->member = 0; cursor->wait_live = cursor->wait_new = false; return -EINPROGRESS;
    }
    return -EAGAIN;
}

int memory_oom_advance(uint32_t budget)
{
    return oom_advance(&global_oom, NULL, budget);
}

int memory_cgroup_oom(struct oom_cursor *cursor, struct cgroup *group)
{
    return oom_advance(cursor, group, 32);
}

void memory_cgroup_oom_reset(struct oom_cursor *cursor)
{
    oom_reset(cursor);
}
