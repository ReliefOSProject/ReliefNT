/* Native x86-64 siginfo queues. Queue ownership follows the pending bitmaps;
 * UID charges outlive credential changes, thread exit and exec leadership changes. */
#include <linux/spinlock.h>
#include <reliefnt/signal.h>
#include <reliefnt/sched.h>
#include <linux/pid_namespace.h>
#include <reliefnt/heap.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/swap.h>
#include <reliefnt/syscall_internal.h>
#include <linux/capability.h>
#include <linux/errno.h>
#ifdef CONFIG_SECCOMP_FILTER
#include <linux/audit.h>
#define SECCOMP_SIGSYS_BIT (UINT64_C(1) << (LINUX_SIGSYS - 1))
#endif

#define KERNEL_SIGINFO_SIZE 48u

struct kernel_sigqueue_entry {
    struct kernel_sigqueue_entry *next, *account_next;
    struct kernel_sigqueue *queue;
    uint64_t *pending;
    uint32_t charged_uid;
    int32_t timer_last_overrun;
    bool timer_reserved;
    struct linux_siginfo info;
};

/* Lock order is scheduler -> signal queue -> heap. Never acquire the scheduler
 * lock here. The account list counts all pending queues per UID. */
static DEFINE_RAW_SPINLOCK(signal_queue_lock);
static struct kernel_sigqueue_entry *signal_accounts;

/** @brief Unlink an entry from the UID accounting list before freeing it. */
static void signal_entry_free(struct kernel_sigqueue_entry *entry)
{
    struct kernel_sigqueue_entry **link = &signal_accounts;
    while (*link != entry) link = &(*link)->account_next;
    *link = entry->account_next;
    kernel_free(entry);
}

/** @brief Check the receiver UID's charge against the caller's soft limit. */
static bool signal_uid_has_room(struct task_struct *task)
{
    uint64_t count = 0;
    for (const struct kernel_sigqueue_entry *entry = signal_accounts; entry; entry = entry->account_next)
        if (entry->charged_uid == task->uid) ++count;
    return count < sched_task_limits(task)->sigpending.rlim_cur;
}

/** @brief Append and publish a signal under the signal queue lock. */
static void signal_entry_append(struct kernel_sigqueue *queue, struct kernel_sigqueue_entry *entry)
{
    if (queue->tail) queue->tail->next = entry;
    else queue->head = entry;
    queue->tail = entry;
}

/** @brief Retire a dequeued entry or return it to its owning timer. */
static void signal_entry_unqueued(struct kernel_sigqueue_entry *entry)
{
    if (!entry->timer_reserved) {
        signal_entry_free(entry);
        return;
    }
    entry->queue = NULL;
    entry->pending = NULL;
    entry->next = NULL;
}

/** @copydoc kernel_signal_timer_reserve */
struct kernel_sigqueue_entry *kernel_signal_timer_reserve(struct task_struct *task,
                                                         const struct linux_siginfo *info)
{
    struct kernel_sigqueue_entry *entry = kernel_malloc(sizeof(*entry));
    if (!entry) return NULL;
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    if (!signal_uid_has_room(task)) {
        raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
        kernel_free(entry);
        return NULL;
    }
    *entry = (struct kernel_sigqueue_entry){
        .account_next = signal_accounts, .charged_uid = task->uid,
        .timer_reserved = true, .info = *info,
    };
    signal_accounts = entry;
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
    return entry;
}

/** @copydoc kernel_signal_timer_queue */
void kernel_signal_timer_queue(struct task_struct *task, bool process,
                               struct kernel_sigqueue_entry *entry, uint64_t expirations)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    uint64_t overruns = expirations;
    if (!entry->queue) {
        entry->queue = process ? sched_task_process_signal_queue(task) : &task->signal_queue;
        entry->pending = process ? sched_task_process_pending(task) : &task->pending_signals;
        signal_entry_append(entry->queue, entry);
        --overruns;
    } else {
        overruns += (uint32_t)entry->info.fields.timer.overrun;
    }
    entry->info.fields.timer.overrun = overruns > INT32_MAX ? INT32_MAX : (int32_t)overruns;
    __atomic_fetch_or(entry->pending, 1ULL << (entry->info.signo - 1), __ATOMIC_SEQ_CST);
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
}

/** @copydoc kernel_signal_timer_release */
void kernel_signal_timer_release(struct kernel_sigqueue_entry *entry, bool discard)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    struct kernel_sigqueue *queue = entry->queue;
    entry->timer_reserved = false;
    if (queue && discard) {
        struct kernel_sigqueue_entry **link = &queue->head, *previous = NULL;
        while (*link != entry) {
            previous = *link;
            link = &(*link)->next;
        }
        *link = entry->next;
        if (queue->tail == entry) queue->tail = previous;
        struct kernel_sigqueue_entry *other = queue->head;
        while (other && other->info.signo != entry->info.signo) other = other->next;
        if (!other)
            __atomic_fetch_and(entry->pending, ~(1ULL << (entry->info.signo - 1)), __ATOMIC_SEQ_CST);
        queue = NULL;
    }
    if (!queue) signal_entry_free(entry);
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
}

/** @copydoc kernel_signal_timer_overrun */
int kernel_signal_timer_overrun(struct kernel_sigqueue_entry *entry)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    int overrun = entry->timer_last_overrun;
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
    return overrun;
}

/** @copydoc kernel_signal_timer_reset */
void kernel_signal_timer_reset(struct kernel_sigqueue_entry *entry)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    entry->timer_last_overrun = 0;
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
}

/** @brief Return whether SIG_DFL discards this native Linux signal. */
bool kernel_signal_default_ignored(int sig)
{
    return sig == 17 || sig == 18 || sig == 23 || sig == 28;
}

int kernel_signal_fatal_pending(const struct task_struct *task)
{
    if (sched_task_tgid(task) == 1) return 0;
    uint64_t pending = sched_task_pending(task) & ~task->blocked_signals;
    if (sched_task_pending(task) & (1ULL << 8)) return 9;
    if (task->ptrace_tracer_pid) return 0;
    /* Linux complete_signal starts group exit for default non-core signals.
     * Core-dumping signals await normal delivery, even in TASK_KILLABLE. */
    const uint64_t core = (1ULL << 2) | (1ULL << 3) | (1ULL << 4) |
        (1ULL << 5) | (1ULL << 6) | (1ULL << 7) | (1ULL << 10) |
        (1ULL << 23) | (1ULL << 24) | (1ULL << 30);
    pending &= ~core;
    while (pending) {
        int sig = __builtin_ctzll(pending) + 1;
        pending &= pending - 1;
        if (!kernel_signal_default_ignored(sig) && !(sig >= 19 && sig <= 22) &&
            !sched_task_actions(task)[sig].handler) return sig;
    }
    return 0;
}

/**
 * @brief Append a siginfo under the queue lock and account it to the receiver UID.
 * @param task Receiver, with lifetime pinned by the caller.
 * @param process Select the shared process queue instead of the private queue.
 * @param sig Valid native signal number (1..64).
 * @param info User signal data, or NULL for SI_KERNEL with allocation fallback.
 * @return Zero after queuing/coalescing, -EAGAIN for RT overflow, or -EINVAL.
 */
int kernel_signal_enqueue(struct task_struct *task, bool process, int sig,
                           const struct linux_siginfo *info)
{
    if (!task || sig <= 0 || sig >= LINUX_NSIG) return -LINUX_EINVAL;
    uint64_t flags, bit = 1ULL << (sig - 1);
    uint64_t *pending = process ? sched_task_process_pending(task) : &task->pending_signals;
    struct kernel_sigqueue *queue = process ? sched_task_process_signal_queue(task) : &task->signal_queue;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    if (sig < LINUX_SIGRTMIN && (__atomic_load_n(pending, __ATOMIC_SEQ_CST) & bit)) {
        raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
        return 0;
    }
    struct kernel_sigqueue_entry *entry = NULL;
    if (sig != 9) {
        bool override = sig < LINUX_SIGRTMIN && (!info || info->code >= 0);
        if (override || signal_uid_has_room(task))
            entry = kernel_malloc(sizeof(*entry));
        if (!entry && sig >= LINUX_SIGRTMIN && info && info->code != LINUX_SI_USER) {
            raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
            return -LINUX_EAGAIN;
        }
    }
    if (entry) {
        *entry = (struct kernel_sigqueue_entry){.charged_uid = task->uid,
            .info = {.signo = sig, .code = LINUX_SI_KERNEL}};
        if (info) __builtin_memcpy(&entry->info, info, KERNEL_SIGINFO_SIZE);
        entry->info.signo = sig;
        entry->account_next = signal_accounts;
        signal_accounts = entry;
        signal_entry_append(queue, entry);
    }
    __atomic_fetch_or(pending, bit, __ATOMIC_SEQ_CST);
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
    return 0;
}

#ifdef CONFIG_SECCOMP_FILTER
/** @brief Queue the caller's synchronous seccomp trap and its exact payload.
 * @param task Current execution-owned thread; SIGSYS is caught and unblocked.
 * @param ip Saved user IP after the syscall instruction.
 * @param nr Native syscall number. @param data Filter's 16-bit payload.
 * The embedded record survives pressure and is selected before an ordinary
 * private SIGSYS with the same number. No allocation or shared signal.
 */
void kernel_signal_enqueue_seccomp(struct task_struct *task, uint64_t ip, int32_t nr, uint16_t data)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    task->seccomp_sigsys = (struct task_seccomp_sigsys){ip, nr, data, true};
    __atomic_fetch_or(&task->pending_signals, SECCOMP_SIGSYS_BIT, __ATOMIC_SEQ_CST);
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
}
#endif

/**
 * @brief Remove selected queued signals, their bits and their original UID charges.
 * @param task Receiver whose lifetime is pinned by the caller.
 * @param process Select shared rather than private pending state.
 * @param mask Signals to discard, with bit zero representing signal one.
 */
void kernel_signal_flush(struct task_struct *task, bool process, uint64_t mask)
{
    uint64_t flags;
    uint64_t *pending = process ? sched_task_process_pending(task) : &task->pending_signals;
    struct kernel_sigqueue *queue = process ? sched_task_process_signal_queue(task) : &task->signal_queue;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
#ifdef CONFIG_SECCOMP_FILTER
    if (!process && (mask & SECCOMP_SIGSYS_BIT)) task->seccomp_sigsys.pending = false;
#endif
    struct kernel_sigqueue_entry **link = &queue->head, *previous = NULL;
    while (*link) {
        struct kernel_sigqueue_entry *entry = *link;
        if (mask & (1ULL << (entry->info.signo - 1))) {
            *link = entry->next;
            if (queue->tail == entry) queue->tail = previous;
            signal_entry_unqueued(entry);
        } else {
            previous = entry;
            link = &entry->next;
        }
    }
    __atomic_fetch_and(pending, ~mask, __ATOMIC_SEQ_CST);
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
}

/** @brief Select the next signal bit using the same priority as dequeue.
 * @param ready Eligible pending bits. @return Signal number or zero.
 */
static int signal_select(uint64_t ready)
{
    const uint64_t synchronous = (1ULL << 3) | (1ULL << 4) | (1ULL << 6) |
        (1ULL << 7) | (1ULL << 10) | (1ULL << 30);
    if (ready & synchronous) ready &= synchronous;
    return ready ? __builtin_ctzll(ready) + 1 : 0;
}

/** @brief Observe the next eligible signal without dequeuing its payload.
 * @param task Live receiving task. @param allowed Eligible signal bits.
 * @return Signal number in normal priority order or zero.
 */
int kernel_signal_peek(struct task_struct *task, uint64_t allowed)
{
    uint64_t flags;
    int sig;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    sig = signal_select(__atomic_load_n(&task->pending_signals, __ATOMIC_SEQ_CST) & allowed);
    if (!sig) sig = signal_select(__atomic_load_n(sched_task_process_pending(task),
                                                  __ATOMIC_SEQ_CST) & allowed);
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
    return sig;
}

/**
 * @brief Consume one signal with Linux private/shared, synchronous and FIFO ordering.
 * @param task Receiver whose lifetime is pinned by the caller.
 * @param allowed Signals eligible for this wait or handler delivery.
 * @param info Receives the native payload, with the ABI expansion zeroed.
 * @return Signal number consumed, or zero when none is eligible.
 */
int kernel_signal_dequeue(struct task_struct *task, uint64_t allowed, struct linux_siginfo *info)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    for (unsigned process = 0; process < 2; ++process) {
        uint64_t *pending = process ? sched_task_process_pending(task) : &task->pending_signals;
        struct kernel_sigqueue *queue = process ? sched_task_process_signal_queue(task) : &task->signal_queue;
        uint64_t ready = __atomic_load_n(pending, __ATOMIC_SEQ_CST) & allowed;
        if (!ready) continue;
        int sig = signal_select(ready);
        uint64_t bit = 1ULL << (sig - 1);
        struct kernel_sigqueue_entry **link = &queue->head, *previous = NULL;
        while (*link && (*link)->info.signo != sig) {
            previous = *link;
            link = &(*link)->next;
        }
#ifdef CONFIG_SECCOMP_FILTER
        if (!process && sig == LINUX_SIGSYS && task->seccomp_sigsys.pending) {
            struct task_seccomp_sigsys payload = task->seccomp_sigsys;
            task->seccomp_sigsys.pending = false;
            *info = (struct linux_siginfo){
                .signo = LINUX_SIGSYS,
                .error = payload.data,
                .code = LINUX_SYS_SECCOMP_CODE,
                .fields.sys = {payload.ip, payload.nr, AUDIT_ARCH_X86_64},
            };
            if (!*link) __atomic_fetch_and(pending, ~bit, __ATOMIC_SEQ_CST);
            raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
            return sig;
        }
#endif
        *info = (struct linux_siginfo){.signo = sig, .code = LINUX_SI_USER};
        if (*link) {
            struct kernel_sigqueue_entry *entry = *link;
            *info = entry->info;
            *link = entry->next;
            if (queue->tail == entry) queue->tail = previous;
            if (entry->timer_reserved) entry->timer_last_overrun = info->fields.timer.overrun;
            signal_entry_unqueued(entry);
        }
        bool more = false;
        for (struct kernel_sigqueue_entry *entry = queue->head; entry; entry = entry->next)
            if (entry->info.signo == sig) { more = true; break; }
        if (!more) __atomic_fetch_and(pending, ~bit, __ATOMIC_SEQ_CST);
        raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
        if (process && sig == 14) sched_alarm_rearm(task);
        return sig;
    }
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
    return 0;
}

/**
 * @brief Transfer the shared queue and bitmap when exec replaces the group leader.
 * @param task Sole surviving group member, with other members already quiesced.
 */
void kernel_signal_detach_process(struct task_struct *task)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&signal_queue_lock, flags);
    uint64_t *old_pending = sched_task_process_pending(task);
    task->process_pending_signals = *old_pending;
    if (old_pending != &task->process_pending_signals) *old_pending = 0;
    task->shared_process_pending = NULL;
    struct kernel_sigqueue *old_queue = sched_task_process_signal_queue(task);
    if (old_queue != &task->process_signal_queue) {
        task->process_signal_queue = *old_queue;
        *old_queue = (struct kernel_sigqueue){0};
    }
    task->shared_process_signal_queue = NULL;
    raw_spin_unlock_irqrestore(&signal_queue_lock, flags);
}

/** @brief Match Linux 6.12 known_siginfo_layout for native x86-64. */
static bool signal_known_layout(int sig, int code)
{
    if (code == LINUX_SI_KERNEL) return true;
    if (code <= 0) return code >= -7 || code == -60;
    int limit = 6;
    switch (sig) {
    case 4: limit = 11; break;
    case 8: limit = 15; break;
    case 11: limit = 10; break;
    case 7: limit = 5; break;
    case 31: limit = 2; break;
    }
    return code <= limit;
}

/** @brief Import native user siginfo while preserving its reported signo.
 * @param caller Borrowed calling task for prefaulting, or NULL to skip prefault.
 * @param pointer User address of the native siginfo; checked before access.
 * @param sig Requested signal selecting the meaningful siginfo layout.
 * @param info Required kernel output; zeroed first, not retained.
 * @return Zero, -EFAULT/-E2BIG, or KERNEL_SYSCALL_SWAP_CONTENDED before enqueue.
 * Execution ownership required; caller holds no spinlock across prefaulting.
 */
int kernel_signal_import_info(struct task_struct *caller, uint64_t pointer, int sig,
                              struct linux_siginfo *info)
{
    *info = (struct linux_siginfo){0};
    /* Prefault before enqueue; known layouts never inspect the unused tail. */
    if (caller) {
        int prep=swap_prepare_user_range(caller,pointer,KERNEL_SIGINFO_SIZE,false);
        if(prep==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
        if(prep<0)return -LINUX_EFAULT;
    }
    if (!user_range_ok(pointer, KERNEL_SIGINFO_SIZE)) return -LINUX_EFAULT;
    __builtin_memcpy(info, (const void *)(uintptr_t)pointer, KERNEL_SIGINFO_SIZE);
    if (!signal_known_layout(sig, info->code)) {
        if (pointer > UINT64_MAX - sizeof(*info)) return -LINUX_EFAULT;
        if (caller) {
            int prep=swap_prepare_user_range(caller,pointer+KERNEL_SIGINFO_SIZE,
                                             sizeof(*info)-KERNEL_SIGINFO_SIZE,false);
            if(prep==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
            if(prep<0)return -LINUX_EFAULT;
        }
        if (!user_range_ok(pointer + KERNEL_SIGINFO_SIZE, sizeof(*info) - KERNEL_SIGINFO_SIZE))
            return -LINUX_EFAULT;
        const unsigned char *extra = (const void *)(uintptr_t)(pointer + KERNEL_SIGINFO_SIZE);
        for (unsigned i = 0; i < sizeof(*info) - KERNEL_SIGINFO_SIZE; ++i)
            if (extra[i]) return -LINUX_E2BIG;
    }
    return 0;
}

/** @brief Apply native Linux same-group, credential and CAP_KILL signal rules.
 * @param caller Borrowed sender under execution ownership, nullable.
 * @param target Borrowed identity-checked receiver, nullable.
 * @param sig Requested signal; SIGCONT also admits the same-session exception.
 * @return True when the sender is authorized, false for NULL tasks or denial.
 * Takes no locks or references and does not queue a signal.
 * The CAP_KILL override is scoped to the target's owning user namespace.
 */
bool kernel_signal_may_send(const struct task_struct *caller, const struct task_struct *target, int sig)
{
    if (!caller || !target) return false;
    if (sig > 0 && (unsigned)sig < KERNEL_SIGNAL_ACTION_MAX &&
        caller->pid_ns == target->pid_ns &&
        pid_namespace_tgid_nr(target, caller->pid_ns) == 1 &&
        sched_task_actions(target)[sig].handler <= 1) return false;
    return (sched_task_tgid(caller) == sched_task_tgid(target) ||
        task_ns_capable(caller, target->user_ns, CAP_KILL) ||
        caller->uid == target->uid || caller->uid == target->suid ||
        caller->euid == target->uid || caller->euid == target->suid ||
        (sig == 18 && caller->process_session == target->process_session));
}

/** @copydoc kernel_signal_translate_user_info */
void kernel_signal_translate_user_info(const struct task_struct *sender, const struct task_struct *target,
                                       struct linux_siginfo *info)
{
    int code = info->code;
    if (code == LINUX_SI_TIMER || code == -5) return;
    if (code == LINUX_SI_USER || code == LINUX_SI_TKILL)
        info->fields.sender.pid = (int32_t)pid_namespace_tgid_nr(sender, target->pid_ns);
    if (sender->user_ns == target->user_ns) return;
    if (code > 0 && code < LINUX_SI_KERNEL && !(info->signo == 17 && code <= 6)) {
        /* Positive codes through six use fault, syscall or poll payloads.
         * Larger defined fault codes still overlap the sender UID field. */
        int limit = 6;
        switch (info->signo) {
        case 4: limit = 11; break;
        case 8: limit = 15; break;
        case 11: limit = 10; break;
        }
        if (code <= limit) return;
    }
    uint32_t uid = user_namespace_id_to_kernel(sender->user_ns, false, info->fields.sender.uid);
    info->fields.sender.uid = user_namespace_id_from_kernel_munged(target->user_ns, false, uid);
}

/** @brief Import and send a user-queued signal through numeric PID/TID lookup.
 * @param tgid Target PID, or required thread-group ID when thread is true.
 * @param tid Target TID for thread-directed sends; ignored otherwise.
 * @param sig Native signal number, or zero to check permission and existence.
 * @param pointer Checked user address of the native siginfo to import.
 * @param thread Select rt_tgsigqueueinfo rather than rt_sigqueueinfo semantics.
 * @return Zero on acceptance, negative Linux errno, or a pre-enqueue swap retry.
 * Current task execution ownership required; no spinlock held across import,
 * queueing or wakeup. Does not retain user memory or target references.
 */
int64_t kernel_signal_queueinfo(int32_t tgid, int32_t tid, int sig,
                                uint64_t pointer, bool thread)
{
    struct linux_siginfo info;
    struct task_struct *caller = sched_current_task();
    int rc = kernel_signal_import_info(caller, pointer, sig, &info);
    if (rc) return rc;
    info.signo = sig;
    if (thread && (tgid <= 0 || tid <= 0)) return -LINUX_EINVAL;
    if (!caller) return -LINUX_ESRCH;
    int32_t pid = thread ? tid : tgid;
    if ((info.code >= 0 || info.code == LINUX_SI_TKILL) &&
        pid_namespace_task_nr(caller, caller->pid_ns) != (uint32_t)pid)
        return -LINUX_EPERM;
    struct task_struct *target = pid > 0 ? pid_namespace_find_task(caller->pid_ns,
        (uint32_t)pid, thread) : NULL;
    struct task_struct *group = thread && tgid > 0 ? pid_namespace_find_task(caller->pid_ns,
        (uint32_t)tgid, false) : target;
    if (!target || target->kind != TASK_KIND_USER ||
        (thread && (!group || sched_task_tgid(target) != sched_task_tgid(group))))
        return -LINUX_ESRCH;
    if (sig < 0 || sig >= LINUX_NSIG) return -LINUX_EINVAL;
    if (info.code <= 0 && !kernel_signal_may_send(caller, target, sig)) return -LINUX_EPERM;
    if (!sig) return 0;
    kernel_signal_translate_user_info(caller, target, &info);
    if (thread)
        return target->state == TASK_EXITED ? 0 : kernel_signal_queue_task_info(target, sig, &info);
    return sched_signal_user_process_info(sched_task_tgid(target), sig, &info);
}
