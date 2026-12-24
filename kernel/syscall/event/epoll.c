#include "../internal.h"
#include <reliefnt/kmsg.h>
#include <reliefnt/swap.h>
#include <reliefnt/netlink.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/net_udp.h>

#define EPOLL_SOURCE_BUCKETS 64u

/* Publishers can run from IRQ or parallel I/O. They only use the stable watch
 * links, notification counters and scheduler queues, never provider callbacks
 * or the watch vector. Control operations also hold execution ownership. */
static struct kernel_spinlock epoll_source_lock = KERNEL_SPINLOCK_INIT;
struct task_epoll_source {
    struct task_epoll_source *next;
    struct task_epoll_watch *watchers;
    enum kernel_poll_source_type type;
    uintptr_t id;
    bool poll_fallback;
};

static struct task_epoll_source *epoll_sources[EPOLL_SOURCE_BUCKETS];
static uint32_t epoll_fallback_sources;

struct epoll_source_snapshot {
    uint64_t notification;
};

/** @brief Match Linux's exclusive poll-key rule for one epoll callback.
 * @param watch Registered source interest.
 * @param events Poll key supplied by the readiness publisher.
 * @return True when this callback consumes the source's exclusive wake quota.
 */
static bool epoll_exclusive_wakeup_matches(const struct task_epoll_watch *watch,
                                           uint32_t events)
{
    switch (events & (POLLIN | POLLOUT)) {
    case POLLIN:
        return (watch->source_events & POLLIN) != 0;
    case POLLOUT:
        return (watch->source_events & POLLOUT) != 0;
    case 0:
        return true;
    default:
        /* Linux queues and wakes this epoll, but the combined poll key does
         * not consume the source wait queue's exclusive wake allowance. */
        return false;
    }
}

static struct task_epoll_source **epoll_source_bucket(
    enum kernel_poll_source_type type, uintptr_t id)
{
    return &epoll_sources[(id ^ (id >> 6) ^ (id >> 12) ^ type) %
                          EPOLL_SOURCE_BUCKETS];
}

static struct task_epoll_source *epoll_source_find_locked(
    enum kernel_poll_source_type type, uintptr_t id)
{
    for (struct task_epoll_source *source = *epoll_source_bucket(type, id);
         source; source = source->next)
        if (source->type == type && source->id == id) return source;
    return NULL;
}

static void epoll_notify_source_locked(struct task_epoll_source *source,
                                       uint32_t events)
{
    if (!source) return;
    bool exclusive_selected = false;
    for (struct task_epoll_watch *watch = source->watchers;
         watch; watch = watch->source_next) {
        if (events && !(events & watch->source_events)) continue;
        struct task_epoll *epoll = watch->epoll;
        if (watch->exclusive) {
            if (exclusive_selected) continue;
            watch->ready_pending = true;
        }
        ++watch->notification;
        __atomic_add_fetch(&epoll->notification, 1, __ATOMIC_RELEASE);
        uint32_t waiter_woken = kernel_wait_queue_wake_one_interruptible(&epoll->waiters);
        if (watch->exclusive && waiter_woken &&
            epoll_exclusive_wakeup_matches(watch, events))
            exclusive_selected = true;
    }
}

void task_epoll_notify_source(enum kernel_poll_source_type type, uintptr_t id,
                             uint32_t events)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    epoll_notify_source_locked(epoll_source_find_locked(type, id), events);
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
}

/** @brief Wake at most one exclusive epoll instance for each fallback source. */
void task_epoll_notify_fallback_sources(void)
{
    uint64_t flags;
    if (!__atomic_load_n(&epoll_fallback_sources, __ATOMIC_RELAXED)) return;

    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    for (uint32_t bucket = 0; bucket < EPOLL_SOURCE_BUCKETS; ++bucket) {
        for (struct task_epoll_source *source = epoll_sources[bucket];
             source; source = source->next)
            if (source->poll_fallback) epoll_notify_source_locked(source, 0);
    }
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
}

static int epoll_source_link(struct task_epoll_watch *watch)
{
    if (!watch->source_type) return 0;
    struct task_epoll_source *candidate = NULL;
    uint64_t flags;

    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    struct task_epoll_source *source =
        epoll_source_find_locked(watch->source_type, watch->source_id);
    if (source) {
        struct task_epoll_watch **link = &source->watchers;
        if (watch->exclusive)
            while (*link) link = &(*link)->source_next;
        watch->source_next = *link;
        *link = watch;
        watch->source = source;
        kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
        return 0;
    }
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);

    candidate = kernel_malloc(sizeof(*candidate));
    if (!candidate) return -RELIEFOS_ENOMEM;
    *candidate = (struct task_epoll_source){
        .type = watch->source_type,
        .id = watch->source_id,
        .poll_fallback = watch->poll_fallback,
    };

    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    source = epoll_source_find_locked(watch->source_type, watch->source_id);
    if (!source) {
        struct task_epoll_source **bucket =
            epoll_source_bucket(watch->source_type, watch->source_id);
        candidate->next = *bucket;
        *bucket = candidate;
        source = candidate;
        candidate = NULL;
        if (source->poll_fallback)
            __atomic_add_fetch(&epoll_fallback_sources, 1, __ATOMIC_RELEASE);
    }
    struct task_epoll_watch **link = &source->watchers;
    if (watch->exclusive)
        while (*link) link = &(*link)->source_next;
    watch->source_next = *link;
    *link = watch;
    watch->source = source;
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
    if (candidate) kernel_free(candidate);
    return 0;
}

static void epoll_source_unlink(struct task_epoll_watch *watch)
{
    if (!watch->source) return;
    struct task_epoll_source *source;
    struct task_epoll_source *retired = NULL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    source = watch->source;
    struct task_epoll_watch **link = &source->watchers;
    while (*link && *link != watch) link = &(*link)->source_next;
    if (*link) {
        *link = watch->source_next;
        if (!source->watchers) {
            struct task_epoll_source **bucket =
                epoll_source_bucket(source->type, source->id);
            while (*bucket && *bucket != source) bucket = &(*bucket)->next;
            if (*bucket) {
                *bucket = source->next;
                if (source->poll_fallback)
                    __atomic_sub_fetch(&epoll_fallback_sources, 1, __ATOMIC_RELEASE);
                retired = source;
            }
        }
    }
    watch->source = NULL;
    watch->source_next = NULL;
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
    if (retired) kernel_free(retired);
}

static void epoll_interest_changed(struct task_epoll *epoll)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    __atomic_add_fetch(&epoll->notification, 1, __ATOMIC_RELEASE);
    (void)kernel_wait_queue_wake_one_interruptible(&epoll->waiters);
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
}

/** @brief Sample exclusive notification state before probing its source. */
static bool epoll_watch_begin_probe(struct task_epoll_watch *watch,
                                    struct epoll_source_snapshot *snapshot)
{
    *snapshot = (struct epoll_source_snapshot){0};
    if (!watch) return true;
    uint64_t flags;
    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    snapshot->notification = watch->notification;
    bool pending = watch->ready_pending;
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
    if (!watch->source_type) return true;
    return !watch->exclusive || pending;
}

/** @brief Retire a stale exclusive notification without losing a racing event. */
static void epoll_watch_clear_pending(struct task_epoll_watch *watch,
                                     uint64_t notification)
{
    if (!watch || !watch->exclusive) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    if (watch->notification == notification) watch->ready_pending = false;
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
}

/**
 * @brief Snapshot input progress for providers with edge-triggered readiness.
 * @param file Pinned watched description, or NULL for a PTY watch.
 * @param progress_events Receives the ready bits refreshed by a new generation.
 * @return Provider, visible evdev or socket receive generation.
 * Execution-owned context. Evdev filtering matches read/poll and does not
 * expose other VTs, devices or exclusive grabs. No UAPI state is modified.
 */
static uint64_t epoll_event_generation(const struct task_file *file, uint32_t *progress_events)
{
    uint64_t generation;
    short ready;
    *progress_events = EPOLLIN | EPOLLPRI | EPOLLRDNORM | EPOLLRDBAND | EPOLLMSG | EPOLLRDHUP;
    if (file && (file->node.flags & STORAGE_NODE_FLAG_PROC_KMSG)) {
        (void)printk_stream_poll(&generation);
        return generation;
    }
    if (file && vfs_file_poll(file->provider_file, 0, false, &generation, &ready)) {
        /* Generated notifications may use only EPOLLERR (no interest bits). */
        *progress_events |= EPOLLERR;
        return generation;
    }
    if (file && (file->flags & TASK_FILE_FLAG_TIMERFD) && file->aux) {
        const struct task_timerfd *timer = (const void *)(uintptr_t)file->aux;
        return timer->event_generation;
    }
    if (task_device_is_evdev(file) && !file->input_revoked)
        return input_evdev_event_generation_vt(file->node.first_cluster,
                                               file->aux2, file->input_vt);
    if (file && (file->flags & TASK_FILE_FLAG_DEV_NODE) &&
        file->node.first_cluster == STORAGE_DEV_KIND_KMSG) return kmsg_next_sequence();
    return task_socket_event_generation(file);
}

/**
 * @brief Determine which ready bits are new for an edge-triggered registration.
 * @param entry Watched registration; does not consume or mutate it.
 * @param file Pinned watched description, or NULL for a PTY.
 * @param ready Current epoll readiness bits.
 * @param generation Receives the current input/provider generation.
 * @param write_generation Receives the current write-wake generation.
 * @return Ready bits not previously delivered or refreshed by provider progress.
 */
static uint32_t epoll_new_edges(const struct task_epoll_entry *entry,
                                const struct task_file *file, uint32_t ready,
                                uint64_t notification, uint64_t *generation,
                                uint64_t *write_generation)
{
    if (file && (file->flags & TASK_FILE_FLAG_EVENTFD)) {
        /* Linux queues a wake on each eventfd write/read even if the
         * counter never crosses the readable/writable threshold. */
        *generation = file->eventfd_read_generation;
        *write_generation = file->eventfd_write_generation;
        uint32_t edge = ready & ~entry->ready;
        if ((entry->events & EPOLLIN) && *generation != entry->generation)
            edge |= ready & EPOLLIN;
        if ((entry->events & EPOLLOUT) && *write_generation != entry->write_generation)
            edge |= ready & EPOLLOUT;
        if (entry->watch && entry->watch->source_type &&
            !entry->watch->poll_fallback &&
            notification != entry->source_notification)
            return ready;
        return edge;
    }
    uint32_t progress_events;
    *generation = epoll_event_generation(file, &progress_events);
    *write_generation = task_socket_write_generation(file);
    uint32_t edge = ready & ~entry->ready;
    if (*generation != entry->generation) edge |= ready & progress_events;
    if (*write_generation != entry->write_generation) edge |= ready & EPOLLOUT;
    if (entry->watch && entry->watch->source_type &&
        !entry->watch->poll_fallback &&
        notification != entry->source_notification)
        edge |= ready;
    return edge;
}

/** @brief Prepare exactly one bounded epoll operand at the outer syscall gate.
 * @param task Current task. @param address User operand. @param size Bytes.
 * @param writing Output access when true. @return Zero, EFAULT, or private
 * prerequisite contention; no provider or usercopy lock is held here.
 */
static int epoll_prepare_user(struct task *task, uint64_t address, uint64_t size,
                              bool writing)
{
    int rc=swap_prepare_user_range(task,address,size,writing);
    if(rc==SWAP_STORAGE_CONTENDED)return KERNEL_SYSCALL_SWAP_CONTENDED;
    return rc<0 ? -RELIEFOS_EFAULT : 0;
}

/** @brief Translate Linux epoll interest bits into poll readiness bits. */
static uint32_t epoll_to_poll(uint32_t events);

/** @brief Translate poll readiness bits into Linux epoll event bits. */
static uint32_t poll_to_epoll(short events);

/** @brief Resolve an epoll descriptor to its heap-owned watch set. */
static struct task_epoll *task_epoll_for_fd(struct task *task, int fd);

/** @brief Check whether an epoll event mask contains only supported bits. */
static int epoll_event_valid(uint32_t events);

/** @brief Probe an epoll watch set and copy ready events to the caller. */
static int64_t syscall_epoll_wait_common(struct task *task, struct task_epoll *epoll,
                                         uint64_t events_ptr, uint32_t maxevents,
                                         int64_t timeout_ms);

/**
 * @brief Grow the epoll watch vector without publishing partial state.
 * @param epoll Epoll state serialized by the syscall execution transaction.
 * @return Zero after growth or -ENOMEM when capacity or allocation is exhausted.
 */
static int task_epoll_grow(struct task_epoll *epoll)
{
    uint32_t capacity = epoll->capacity;
    uint32_t new_capacity;
    size_t bytes;
    struct task_epoll_entry *item;

    if (!capacity) {
        new_capacity = TASK_EPOLL_INITIAL_ENTRIES;
    } else {
        if (capacity > UINT32_MAX / 2u) return -RELIEFOS_ENOMEM;
        new_capacity = capacity * 2u;
    }
    bytes = (size_t)new_capacity * sizeof(*item);
    if (new_capacity && bytes / sizeof(*item) != (size_t)new_capacity)
        return -RELIEFOS_ENOMEM;
    item = kernel_malloc(bytes);
    if (!item) return -RELIEFOS_ENOMEM;
    __builtin_memset(item, 0, bytes);
    if (epoll->item && capacity)
        __builtin_memcpy(item, epoll->item, (size_t)capacity * sizeof(*item));
    kernel_free(epoll->item);
    epoll->item = item;
    epoll->capacity = new_capacity;
    return 0;
}


/* Linux permits four epoll-to-epoll edges (five epoll instances). */
#define TASK_EPOLL_MAX_NESTS 4u

/**
 * @brief Borrow a watch's nested epoll while its target OFD is still live.
 */
static struct task_epoll *task_epoll_watch_target(const struct task_epoll_watch *watch)
{
    struct task_file *file = watch ? watch->file : NULL;
    return file && (file->flags & TASK_FILE_FLAG_EPOLL)
        ? (struct task_epoll *)(uintptr_t)file->aux : NULL;
}

/**
 * @brief Measure the descendant chain and reject reaching the inserting epoll.
 * @param epoll Stable graph node under the syscall execution transaction.
 * @param inserting Node receiving the new edge.
 * @param depth Number of existing descendant edges traversed.
 * @return Maximum remaining height or -ELOOP for a cycle/overdeep graph.
 */
static int task_epoll_height(struct task_epoll *epoll, struct task_epoll *inserting,
                              uint32_t depth)
{
    if (epoll == inserting || depth > TASK_EPOLL_MAX_NESTS) return -ELOOP;
    int height = 0;
    for (uint32_t i = 0; i < epoll->capacity; ++i) {
        struct task_epoll_entry *entry = &epoll->item[i];
        struct task_epoll *child = entry->active ? task_epoll_watch_target(entry->watch) : NULL;
        if (!child) continue;
        int below = task_epoll_height(child, inserting, depth + 1u);
        if (below < 0) return below;
        if (height < below + 1) height = below + 1;
    }
    return height;
}

/**
 * @brief Measure all ancestor chains, including watchers in other processes.
 * @param epoll Execution-owned graph node whose reverse links remain live.
 * @param depth Existing ancestor edges traversed; bounds kernel stack use.
 * @return Maximum ancestor height or -ELOOP for an invalid graph.
 */
static int task_epoll_ancestors(struct task_epoll *epoll, uint32_t depth)
{
    if (depth > TASK_EPOLL_MAX_NESTS) return -ELOOP;
    int height = 0;
    for (struct task_epoll_watch *watch = epoll->parents; watch; watch = watch->parent_next) {
        int above = task_epoll_ancestors(watch->epoll, depth + 1u);
        if (above < 0) return above;
        if (height < above + 1) height = above + 1;
    }
    return height;
}

/**
 * @brief Remove a nested watch's weak reverse link before its target can retire.
 */
static void task_epoll_watch_unlink_parent(struct task_epoll_watch *watch)
{
    struct task_epoll *target = task_epoll_watch_target(watch);
    if (!target) return;
    struct task_epoll_watch **cursor = &target->parents;
    while (*cursor && *cursor != watch) cursor = &(*cursor)->parent_next;
    if (*cursor) *cursor = watch->parent_next;
    watch->parent_next = NULL;
}

/**
 * @brief Detach one watch from its borrowed target's reverse list.
 * @param watch Watch node to unlink; null is ignored.
 * @note The target must still be live. Final target release removes its list
 * directly instead of calling this helper.
 */
static void task_epoll_watch_detach(struct task_epoll_watch *watch)
{
    if (!watch) return;
    epoll_source_unlink(watch);
    task_epoll_watch_unlink_parent(watch);
    struct task_epoll_watch **cursor = watch->file ? &watch->file->epoll_watches :
        (watch->pty ? &watch->pty->epoll_watches : NULL);
    while (cursor && *cursor && *cursor != watch) cursor = &(*cursor)->next;
    if (cursor && *cursor == watch) *cursor = watch->next;
}

/**
 * @brief Clear an epoll slot if it still owns the supplied watch node.
 * @param watch Watch node whose epoll slot is being removed.
 * @return True when a live slot was cleared, false if the owner already retired it.
 */
static bool task_epoll_watch_clear_entry(struct task_epoll_watch *watch)
{
    struct task_epoll *epoll = watch ? watch->epoll : NULL;
    if (!epoll || watch->slot >= epoll->capacity) return false;
    struct task_epoll_entry *entry = &epoll->item[watch->slot];
    if (!entry->active || entry->watch != watch) return false;
    *entry = (struct task_epoll_entry){0};
    if (epoll->entries) --epoll->entries;
    if (watch->exclusive) --epoll->exclusive_entries;
    epoll_interest_changed(epoll);
    return true;
}

/**
 * @brief Remove a watch from its target list and owning epoll slot.
 * @param watch Heap-allocated registration node; null is ignored.
 * @return True when an active epoll slot was removed.
 */
static bool task_epoll_watch_remove(struct task_epoll_watch *watch)
{
    bool removed;
    if (!watch) return false;
    task_epoll_watch_detach(watch);
    removed = task_epoll_watch_clear_entry(watch);
    kernel_free(watch);
    return removed;
}

/**
 * @brief Retire all epoll interests before a file OFD's final free.
 * @param description Stable file description whose reference count reached zero.
 * @note Caller holds the global kernel execution transaction. The weak list is
 * consumed before any endpoint or other description-owned resource is released.
 */
void task_epoll_remove_file_description(struct task_file *description)
{
    bool removed = false;
    if (!description) return;
    while (description->epoll_watches) {
        struct task_epoll_watch *watch = description->epoll_watches;
        description->epoll_watches = watch->next;
        epoll_source_unlink(watch);
        task_epoll_watch_unlink_parent(watch);
        watch->file = NULL;
        removed |= task_epoll_watch_clear_entry(watch);
        kernel_free(watch);
    }
    if (removed) kernel_poll_readiness_notify();
}

/**
 * @brief Retire all epoll interests before a PTY OFD's final free.
 * @param description Stable PTY description whose reference count reached zero.
 * @note Caller holds the global kernel execution transaction. The weak list is
 * consumed before the terminal transfer reference is released.
 */
void task_epoll_remove_pty_description(struct task_pty_description *description)
{
    bool removed = false;
    if (!description) return;
    while (description->epoll_watches) {
        struct task_epoll_watch *watch = description->epoll_watches;
        description->epoll_watches = watch->next;
        epoll_source_unlink(watch);
        watch->pty = NULL;
        removed |= task_epoll_watch_clear_entry(watch);
        kernel_free(watch);
    }
    if (removed) kernel_poll_readiness_notify();
}

/**
 * @brief Detach all weak target links and release an epoll state object.
 * @param epoll Heap-owned epoll instance; null is ignored.
 * @note Each registration node is unlinked from its target before the vector
 * and state object are freed; watched open descriptions are never retained here.
 */
void task_epoll_destroy(struct task_epoll *epoll)
{
    if (!epoll) return;
    for (uint32_t i = 0; i < epoll->capacity; ++i) {
        struct task_epoll_watch *watch = epoll->item[i].watch;
        if (!watch) continue;
        task_epoll_watch_detach(watch);
        kernel_free(watch);
    }
    kernel_wait_queue_wake_all(&epoll->waiters);
    kernel_free(epoll->item);
    kernel_free(epoll);
}

/**
 * @brief Translate Linux epoll interests into the poll implementation's mask.
 * @param events Linux epoll interest mask.
 * @return Equivalent POLLIN/POLLOUT/POLLPRI/POLLRDHUP bits.
 */
static uint32_t epoll_to_poll(uint32_t events)
{
    uint32_t result = 0;
    if (events & (EPOLLIN | EPOLLRDNORM | EPOLLRDBAND | EPOLLMSG)) result |= POLLIN;
    if (events & (EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND)) result |= POLLOUT;
    if (events & EPOLLPRI) result |= POLLPRI;
    if (events & EPOLLRDHUP) result |= POLLRDHUP;
    return result;
}

/**
 * @brief Translate poll results into the Linux epoll result mask.
 * @param events Poll result mask.
 * @return Equivalent epoll readiness bits.
 */
static uint32_t poll_to_epoll(short events)
{
    uint32_t result = 0;
    if (events & (POLLIN | POLLRDNORM | POLLRDBAND)) result |= EPOLLIN;
    if (events & (POLLOUT | POLLWRNORM | POLLWRBAND)) result |= EPOLLOUT;
    if (events & POLLPRI) result |= EPOLLPRI;
    if (events & POLLERR) result |= EPOLLERR;
    if (events & POLLHUP) result |= EPOLLHUP;
    if (events & POLLRDHUP) result |= EPOLLRDHUP;
    if (events & POLLNVAL) result |= EPOLLERR;
    return result;
}

/** @brief Probe a retained watch without changing the caller's I/O context. */
static short epoll_probe(struct task *task, const struct task_epoll_entry *entry,
                         uint64_t generation)
{
    const struct task_epoll_watch *watch = entry->watch;
    struct pollfd pollfd = {.fd = entry->fd, .events = epoll_to_poll(entry->events)};
    struct task_file *saved_file = task->syscall_file;
    struct task_pty_fd saved_pty = task->syscall_pty;
    int saved_fd = task->syscall_fd;
    uint64_t saved_deadline = task->poll_deadline_ticks;

    task->syscall_fd = entry->fd;
    task->syscall_file = watch ? watch->file : NULL;
    task->syscall_pty = watch ? watch->pty_alias : (struct task_pty_fd){0};
    (void)syscall_poll_probe(task, &pollfd, 1, 0, generation);
    task->syscall_file = saved_file;
    task->syscall_pty = saved_pty;
    task->syscall_fd = saved_fd;
    task->poll_deadline_ticks = saved_deadline;
    return pollfd.revents;
}

/**
 * @brief Bind an epoll watch to its readiness source and poll-key interests.
 * @param watch Execution-owned watch with a live file or PTY description.
 * @param events Linux epoll interest bits.
 * Signalfd readiness depends on the waiting task's signal queues, not on
 * unrelated descriptor publications. Keep the fallback tick callback for
 * exclusive watches and the periodic probe for nonexclusive waits.
 */
static void epoll_configure_source(struct task_epoll_watch *watch, uint32_t events)
{
    const struct task_file *file = watch->file;
    watch->source_events = epoll_to_poll(events) | POLLERR | POLLHUP;
    if (!file) {
        if (watch->pty) {
            watch->source_type = KERNEL_POLL_SOURCE_FALLBACK_PTY;
            watch->source_id = (uintptr_t)watch->pty;
            watch->poll_fallback = true;
        }
        return;
    }
    if (file->flags & TASK_FILE_FLAG_PIPE) {
        watch->source_type = KERNEL_POLL_SOURCE_PIPE;
        watch->source_id = file->aux;
        uint32_t access = file->flags & RELIEFOS_O_ACCMODE;
        if (access == RELIEFOS_O_RDONLY) watch->source_events &= ~(POLLOUT | POLLERR);
        if (access == RELIEFOS_O_WRONLY) watch->source_events &= ~(POLLIN | POLLHUP);
    } else if (file->flags & TASK_FILE_FLAG_EVENTFD) {
        watch->source_type = KERNEL_POLL_SOURCE_FILE;
        watch->source_id = (uintptr_t)file;
    } else if (file->flags & TASK_FILE_FLAG_SOCKET_UNIX) {
        watch->source_type = KERNEL_POLL_SOURCE_UNIX;
        watch->source_id = file->aux;
    } else if (file->flags & TASK_FILE_FLAG_SOCKET_INET) {
        if (file->kind == TASK_FILE_KIND_NETLINK)
            watch->source_type = KERNEL_POLL_SOURCE_NETLINK;
        else if (file->kind == TASK_FILE_KIND_PACKET)
            watch->source_type = KERNEL_POLL_SOURCE_PACKET;
        else if (file->kind == TASK_FILE_KIND_UDP)
            watch->source_type = KERNEL_POLL_SOURCE_UDP;
        else
            watch->source_type = KERNEL_POLL_SOURCE_TCP;
        watch->source_id = file->aux;
    } else if (file->kind == TASK_FILE_KIND_INOTIFY) {
        watch->source_type = KERNEL_POLL_SOURCE_INOTIFY;
        watch->source_id = file->aux;
    } else if (file->kind == TASK_FILE_KIND_SIGNALFD) {
        watch->source_type = KERNEL_POLL_SOURCE_SIGNALFD;
        watch->source_id = (uintptr_t)file;
        watch->poll_fallback = true;
    } else {
        watch->source_type = KERNEL_POLL_SOURCE_FALLBACK_FILE;
        watch->source_id = (uintptr_t)file;
        watch->poll_fallback = true;
    }
}

/**
 * @brief Resolve a descriptor to an epoll object owned by the task.
 * @param task Descriptor-table owner.
 * @param fd Candidate epoll descriptor.
 * @return Epoll state or null when the descriptor is not an epoll instance.
 */
static struct task_epoll *task_epoll_for_fd(struct task *task, int fd)
{
    struct task_file *file = task_file_for_fd(task, fd);
    if (!file || !(file->flags & TASK_FILE_FLAG_EPOLL) || !file->aux) return NULL;
    return (struct task_epoll *)(uintptr_t)file->aux;
}

/**
 * @brief Check whether an epoll OFD has an eligible event without consuming it.
 * @param task Task whose descriptor and syscall-I/O overrides are used to probe.
 * @param file Epoll open-file description to inspect.
 * @return True when an armed registration is currently ready, otherwise false.
 * @note The probe preserves the caller's I/O overrides and poll deadline. It
 *       does not advance edge state or disarm one-shot registrations.
 */
bool task_epoll_poll_ready(struct task *task, struct task_file *file)
{
    struct task_epoll *epoll;
    uint64_t poll_generation;
    uint64_t saved_deadline;

    if (!task || !file || !(file->flags & TASK_FILE_FLAG_EPOLL) || !file->aux)
        return false;
    epoll = (struct task_epoll *)(uintptr_t)file->aux;
    poll_generation = kernel_poll_readiness_generation();
    saved_deadline = task->poll_deadline_ticks;
    for (uint32_t i = 0; i < epoll->capacity; ++i) {
        struct task_epoll_entry *entry = &epoll->item[i];
        struct task_epoll_watch *watch = entry->watch;
        uint64_t generation, write_generation;

        if (!entry->active || entry->disabled || !watch ||
            (!watch->file && !watch->pty))
            continue;
        struct epoll_source_snapshot source;
        if (!epoll_watch_begin_probe(watch, &source)) continue;
        uint32_t ready = poll_to_epoll(epoll_probe(task, entry, poll_generation));
        if (!ready) {
            epoll_watch_clear_pending(watch, source.notification);
            continue;
        }
        if ((entry->events & EPOLLET) &&
            !epoll_new_edges(entry, watch->file, ready, source.notification,
                             &generation, &write_generation)) {
            epoll_watch_clear_pending(watch, source.notification);
            continue;
        }
        return true;
    }
    task->poll_deadline_ticks = saved_deadline;
    return false;
}

/**
 * @brief Create an epoll descriptor with an initially empty dynamic watch set.
 * @param size Linux epoll_create size hint; zero is invalid only for the legacy call.
 * @param flags Supported creation flags, currently only CLOEXEC.
 * @return Allocated descriptor or negative errno without publishing partial state.
 */
int64_t syscall_epoll_create(uint64_t size, uint32_t flags)
{
    struct task *task = sched_current_task();
    struct storage_node node = {
        .type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE,
    };
    struct task_epoll *epoll;
    struct task_file *file;
    int fd;
    if (!task || (flags & ~LINUX_O_CLOEXEC) || (!flags && !size)) return -RELIEFOS_EINVAL;
    epoll = kernel_malloc(sizeof(*epoll));
    if (!epoll) return -RELIEFOS_ENOMEM;
    *epoll = (struct task_epoll){0};
    kernel_wait_queue_init(&epoll->waiters);
    fd = alloc_task_fd(task, &node, TASK_FILE_FLAG_EPOLL | RELIEFOS_O_RDWR |
                       (flags & LINUX_O_CLOEXEC), NULL);
    if (fd < 0) {
        task_epoll_destroy(epoll);
        return fd;
    }
    file = task_file_for_fd(task, fd);
    if (!file) {
        task_epoll_destroy(epoll);
        return -RELIEFOS_EMFILE;
    }
    file->aux = (uint64_t)(uintptr_t)epoll;
    return fd;
}

/**
 * @brief Validate supported Linux epoll control event bits.
 * @param events User interest mask copied from a checked event structure.
 * @return One when every bit is supported, zero when an unknown bit is set.
 */
static int epoll_event_valid(uint32_t events)
{
    const uint32_t supported = EPOLLIN | EPOLLPRI | EPOLLOUT | EPOLLERR | EPOLLHUP |
        EPOLLRDNORM | EPOLLRDBAND | EPOLLWRNORM | EPOLLWRBAND | EPOLLMSG |
        EPOLLRDHUP | EPOLLEXCLUSIVE | EPOLLWAKEUP | EPOLLONESHOT | EPOLLET;
    return !(events & ~supported);
}

/**
 * @brief Add, modify, or delete one descriptor in an epoll watch set.
 * @param epfd_arg Epoll descriptor number as received from the syscall ABI.
 * @param op_arg EPOLL_CTL_ADD, EPOLL_CTL_MOD, or EPOLL_CTL_DEL.
 * @param fd_arg Watched descriptor number as received by the syscall ABI; the
 *        registration key also records the descriptor's current OFD identity.
 * @param event_ptr Checked user event pointer for ADD/MOD; unused for DEL.
 * @return Zero on success or a negative Linux errno; failed ADD leaves no watch.
 * @note Distinct descriptors referencing one OFD have separate registrations.
 * Closing a number alone does not remove the watch while any total OFD reference
 * (descriptor, SCM_RIGHTS, or in-flight I/O pin) remains.
 * Nested epolls form a DAG of at most four edges. Self-watches return EINVAL;
 * cycles and excessive nesting return ELOOP without publishing a watch.
 */
int64_t syscall_epoll_ctl(uint64_t epfd_arg, uint64_t op_arg,
                                 uint64_t fd_arg, uint64_t event_ptr)
{
    struct task *task = sched_current_task();
    struct task_epoll *epoll;
    struct task_file *target;
    struct task_file *target_pin = NULL;
    struct task_pty_fd *target_pty = NULL;
    struct task_pty_fd pty_snapshot = {0};
    struct task_epoll_watch *watch;
    struct epoll_event event = {0};
    int epfd = (int)epfd_arg;
    int fd = (int)fd_arg;
    uint32_t op = (uint32_t)op_arg;
    int found = -1;
    if (!task || epfd_arg > INT32_MAX || fd_arg > INT32_MAX) return -RELIEFOS_EBADF;
    epoll = task_epoll_for_fd(task, epfd);
    target = task_file_for_fd(task, fd);
    if (!epoll) return -RELIEFOS_EBADF;
    if (target && (target->flags & TASK_FILE_FLAG_EPOLL) &&
        target->aux == (uint64_t)(uintptr_t)epoll) return -RELIEFOS_EINVAL;
    if (op != EPOLL_CTL_DEL && event_ptr) {
        int prep=epoll_prepare_user(task,event_ptr,sizeof(event),false);
        if(prep)return prep;
    }
    if (op != EPOLL_CTL_DEL && (!event_ptr || !user_range_ok(event_ptr, sizeof(event))))
        return -RELIEFOS_EFAULT;
    if (op != EPOLL_CTL_DEL) {
        event = *(const struct epoll_event *)(uintptr_t)event_ptr;
        if (!epoll_event_valid(event.events)) return -RELIEFOS_EINVAL;
        const uint32_t exclusive_allowed = EPOLLIN | EPOLLOUT | EPOLLERR |
            EPOLLHUP | EPOLLWAKEUP | EPOLLET | EPOLLEXCLUSIVE;
        if ((event.events & EPOLLEXCLUSIVE) &&
            (op != EPOLL_CTL_ADD || (event.events & ~exclusive_allowed)))
            return -RELIEFOS_EINVAL;
    }
    if (target) {
        target_pin = task_file_get(target);
        if (!target_pin) return -RELIEFOS_ENOMEM;
    } else {
        int ret = task_pty_ensure_fd(task, fd, &target_pty);
        if (ret < 0) return ret == -RELIEFOS_ENOMEM ? ret : -RELIEFOS_EBADF;
        pty_snapshot = *target_pty;
    }
    for (uint32_t i = 0; i < epoll->capacity; ++i) {
        struct task_epoll_watch *candidate = epoll->item[i].watch;
        bool same_target = target_pin ?
            candidate && candidate->file == target_pin :
            candidate && candidate->pty == pty_snapshot.description;
        if (epoll->item[i].active && epoll->item[i].fd == fd && same_target) {
            found = (int)i;
            break;
        }
    }
    int64_t result = 0;
    if (op == EPOLL_CTL_ADD) {
        if (found >= 0) { result = -RELIEFOS_EEXIST; goto out; }
        if ((event.events & EPOLLEXCLUSIVE) && target_pin &&
            (target_pin->flags & TASK_FILE_FLAG_EPOLL)) {
            result = -RELIEFOS_EINVAL;
            goto out;
        }
        if (target_pin && (target_pin->flags & TASK_FILE_FLAG_EPOLL)) {
            struct task_epoll *nested = (struct task_epoll *)(uintptr_t)target_pin->aux;
            int below = task_epoll_height(nested, epoll, 0);
            int above = task_epoll_ancestors(epoll, 0);
            if (below < 0 || above < 0 || (uint32_t)(above + 1 + below) > TASK_EPOLL_MAX_NESTS) {
                result = -ELOOP;
                goto out;
            }
        }
        uint32_t slot = epoll->capacity;
        for (uint32_t i = 0; i < epoll->capacity; ++i) {
            if (epoll->item[i].active) continue;
            slot = i;
            break;
        }
        if (slot == epoll->capacity) {
            int ret = task_epoll_grow(epoll);
            if (ret < 0) { result = ret; goto out; }
        }
        watch = kernel_malloc(sizeof(*watch));
        if (!watch) { result = -RELIEFOS_ENOMEM; goto out; }
        *watch = (struct task_epoll_watch){.epoll = epoll,
            .file = target_pin, .pty = target_pin ? NULL : pty_snapshot.description,
            .pty_alias = pty_snapshot, .slot = slot,
            .exclusive = (event.events & EPOLLEXCLUSIVE) != 0};
        epoll_configure_source(watch, event.events);
        /* Publish the source callback before exposing the final registration.
         * The following steps cannot fail, and notifications in this interval
         * remain pending for the entry that is about to become active. */
        result = epoll_source_link(watch);
        if (result < 0) {
            kernel_free(watch);
            goto out;
        }
        if (target_pin) {
            watch->next = target_pin->epoll_watches;
            target_pin->epoll_watches = watch;
            struct task_epoll *nested = task_epoll_watch_target(watch);
            if (nested) {
                watch->parent_next = nested->parents;
                nested->parents = watch;
            }
        } else {
            watch->next = pty_snapshot.description->epoll_watches;
            pty_snapshot.description->epoll_watches = watch;
        }
        epoll->item[slot] = (struct task_epoll_entry){
            .fd = fd, .events = event.events, .data = event.data,
            .active = 1, .watch = watch,
        };
        ++epoll->entries;
        if (watch->exclusive) ++epoll->exclusive_entries;
        if (watch->exclusive && poll_to_epoll(epoll_probe(task, &epoll->item[slot],
                                                         kernel_poll_readiness_generation()))) {
            uint64_t flags;
            kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
            watch->ready_pending = true;
            ++watch->notification;
            kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
        }
        epoll_interest_changed(epoll);
        kernel_poll_recheck_source(KERNEL_POLL_SOURCE_EPOLL_CTL, (uintptr_t)epoll);
        goto out;
    }
    if (op == EPOLL_CTL_MOD) {
        if (found < 0) { result = -RELIEFOS_ENOENT; goto out; }
        if (epoll->item[found].events & EPOLLEXCLUSIVE) {
            result = -RELIEFOS_EINVAL;
            goto out;
        }
        uint64_t flags;
        kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
        epoll->item[found].events = event.events;
        epoll->item[found].data = event.data;
        struct task_epoll_entry *entry = &epoll->item[found];
        epoll_configure_source(entry->watch, event.events);
        entry->source_notification = entry->watch->notification;
        kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
        entry->ready = 0;
        entry->disabled = 0;
        entry->generation = 0;
        entry->write_generation = 0;
        epoll_interest_changed(epoll);
        kernel_poll_recheck_source(KERNEL_POLL_SOURCE_EPOLL_CTL, (uintptr_t)epoll);
        goto out;
    }
    if (op == EPOLL_CTL_DEL) {
        if (found < 0) { result = -RELIEFOS_ENOENT; goto out; }
        watch = epoll->item[found].watch;
        if (watch) (void)task_epoll_watch_remove(watch);
        else {
            epoll->item[found] = (struct task_epoll_entry){0};
            --epoll->entries;
            epoll_interest_changed(epoll);
        }
        kernel_poll_recheck_source(KERNEL_POLL_SOURCE_EPOLL_CTL, (uintptr_t)epoll);
        goto out;
    }
    result = -RELIEFOS_EINVAL;
out:
    if (target_pin) task_file_put(target_pin);
    return result;
}

/**
 * @brief Collect the conservative global wait sources for one epoll tree.
 * @param epoll Live instance and watched objects under execution ownership.
 * @param depth Remaining nesting budget; exceeded depth forces a wildcard.
 * @param periodic In/out flag set when at least one provider requires a tick backstop.
 * @return Union of provider and interest-list keys, or all bits for unknown sources.
 * Each instance contributes its control key even when empty or fully disabled:
 * a concurrent ADD or rearm after parking can introduce a new provider.
 */
static uint32_t epoll_global_wait_sources(const struct task_epoll *epoll,
                                          uint32_t depth, bool *periodic)
{
    uint32_t sources = kernel_poll_source_mask(KERNEL_POLL_SOURCE_EPOLL_CTL, (uintptr_t)epoll);
    for (uint32_t i = 0; i < epoll->capacity; ++i) {
        const struct task_epoll_entry *entry = &epoll->item[i];
        if (!entry->active || entry->disabled) continue;
        const struct task_epoll_watch *watch = entry->watch;
        struct task_epoll *child = task_epoll_watch_target(watch);
        if (child) {
            /* Preserve the tick backstop for nested and exclusive descendants. */
            *periodic = true;
            if (!depth) return UINT32_MAX;
            sources |= epoll_global_wait_sources(child, depth - 1, periodic);
        } else if (watch) {
            sources |= kernel_poll_source_mask(watch->source_type, watch->source_id);
            if (watch->source_type != KERNEL_POLL_SOURCE_PIPE &&
                watch->source_type != KERNEL_POLL_SOURCE_FILE &&
                watch->source_type != KERNEL_POLL_SOURCE_INOTIFY)
                *periodic = true;
        } else {
            sources = UINT32_MAX;
        }
        if (sources == UINT32_MAX) {
            *periodic = true;
            break;
        }
    }
    return sources;
}

/**
 * @brief Park using the ordinary source mask or the exclusive callback protocol.
 * @param task Current task; owns the absolute timeout state.
 * @param epoll Pinned instance whose interest tree is stable under execution ownership.
 * @param timeout_ms Linux timeout in milliseconds, with -1 meaning indefinite.
 * @param poll_generation Global generation sampled before the readiness scan.
 * @param notification Instance generation sampled before the scan.
 * @return Private blocked retry status, zero on timeout or negative errno.
 */
static int64_t epoll_park(struct task *task, struct task_epoll *epoll,
                          int64_t timeout_ms, uint64_t poll_generation,
                          uint64_t notification)
{
    if (!epoll->exclusive_entries) {
        bool periodic = false;
        uint32_t sources = epoll_global_wait_sources(epoll, TASK_EPOLL_MAX_NESTS, &periodic);
        return syscall_poll_park(task, timeout_ms, poll_generation, sources, periodic);
    }

    uint64_t now = time_ticks();
    if (!task->poll_deadline_ticks)
    {
        uint64_t span = timeout_ms < 0 ? UINT64_MAX :
                        (uint64_t)timeout_ms / 10u + 1u;
        task->poll_deadline_ticks = span > UINT64_MAX - now
            ? UINT64_MAX : now + span;
    }
    uint64_t wake_tick = task->poll_deadline_ticks;
    if (wake_tick == UINT64_MAX) wake_tick = 0;

    uint64_t flags;
    int parked = 0;
    kernel_spin_lock_irqsave(&epoll_source_lock, &flags);
    if (__atomic_load_n(&epoll->notification, __ATOMIC_RELAXED) == notification)
        parked = kernel_wait_queue_sleep_current_until(&epoll->waiters, wake_tick);
    kernel_spin_unlock_irqrestore(&epoll_source_lock, flags);
    return parked < 0 ? -RELIEFOS_EAGAIN : KERNEL_SYSCALL_BLOCKED;
}

/**
 * @brief Probe registered descriptors and return up to maxevents ready entries.
 * @param task Task whose descriptor table and timeout state are used.
 * @param epoll Dynamic watch set owned by the task's epoll open-file description.
 * @param events_ptr Writable user event array validated before any copyout.
 * @param maxevents Caller-provided event capacity, checked against the ABI limit.
 * @param timeout_ms Linux timeout in milliseconds, with -1 meaning indefinite.
 * @return Number of copied events, zero on timeout, or a negative errno/block token.
 */
static int64_t syscall_epoll_wait_common(struct task *task, struct task_epoll *epoll,
                                         uint64_t events_ptr, uint32_t maxevents,
                                         int64_t timeout_ms)
{
    uint32_t written = 0;
    /* Linux validates maxevents as the caller's output capacity.  It is
     * independent from the number of descriptors currently registered in
     * this epoll instance (which is an internal implementation limit). */
    if (!maxevents || maxevents > INT32_MAX / sizeof(struct epoll_event))
        return -RELIEFOS_EINVAL;
    uint64_t capacity=(uint64_t)maxevents * sizeof(struct epoll_event);
    if (events_ptr < RELIEFNT_USER_BASE || events_ptr >= RELIEFNT_USER_TOP ||
        capacity > RELIEFNT_USER_TOP - events_ptr)
        return -RELIEFOS_EFAULT;
    if (timeout_ms < -1) return -RELIEFOS_EINVAL;
    uint64_t epoll_notification = __atomic_load_n(&epoll->notification, __ATOMIC_ACQUIRE);
    uint64_t poll_generation = kernel_poll_readiness_generation();
    for (uint32_t i = 0; i < epoll->capacity && written < maxevents; ++i) {
        struct task_epoll_entry *entry = &epoll->item[i];
        uint64_t generation = 0, write_generation = 0;
        if (!entry->active || entry->disabled) continue;
        struct task_epoll_watch *watch = entry->watch;
        struct epoll_source_snapshot source;
        if (!epoll_watch_begin_probe(watch, &source)) continue;
        uint32_t ready = poll_to_epoll(epoll_probe(task, entry, poll_generation));
        if (!ready) {
            entry->ready = 0;
            entry->generation = entry->write_generation = 0;
            entry->source_notification = source.notification;
            epoll_watch_clear_pending(watch, source.notification);
            continue;
        }
        uint32_t observed_ready=ready;
        if (entry->events & EPOLLET) {
            /* Provider generations catch transitions between probes. A keyed
             * poll notification refreshes the full current readiness mask. */
            uint32_t edge = epoll_new_edges(entry,
                    entry->watch ? entry->watch->file : NULL, ready,
                    source.notification, &generation, &write_generation);
            if (!edge) {
                entry->ready = ready;
                entry->generation = generation;
                entry->write_generation = write_generation;
                entry->source_notification = source.notification;
                epoll_watch_clear_pending(watch, source.notification);
                continue;
            }
            ready = edge;
        }
        uint64_t output=events_ptr+(uint64_t)written*sizeof(struct epoll_event);
        int prep=epoll_prepare_user(task,output,sizeof(struct epoll_event),true);
        if (prep || !user_range_writable(output,sizeof(struct epoll_event))) {
            if (written) { task->poll_deadline_ticks=0; return written; }
            return prep ? prep : -RELIEFOS_EFAULT;
        }
        ((struct epoll_event *)(uintptr_t)events_ptr)[written++] =
            (struct epoll_event){.events = ready, .data = entry->data};
        if (entry->watch && entry->watch->file) {
            short acknowledged;
            (void)vfs_file_poll(entry->watch->file->provider_file, epoll_to_poll(entry->events),
                                true, NULL, &acknowledged);
        }
        if (entry->events & EPOLLET) {
            entry->ready = observed_ready;
            entry->generation = generation;
            entry->write_generation = write_generation;
        } else entry->ready = ready;
        entry->source_notification = source.notification;
        if (entry->events & EPOLLONESHOT) entry->disabled = 1;
    }
    if (written) {
        task->poll_deadline_ticks = 0;
        return written;
    }
    if (timeout_ms == 0 || (task->poll_deadline_ticks &&
                            time_ticks() >= task->poll_deadline_ticks)) {
        task->poll_deadline_ticks = 0;
        return 0;
    }
    return epoll_park(task, epoll, timeout_ms, poll_generation, epoll_notification);
}

/**
 * @brief Wait for events on an epoll descriptor using Linux syscall arguments.
 * @param epfd_arg Epoll descriptor number.
 * @param events_ptr Writable output array of epoll_event records.
 * @param maxevents_arg Number of output records available to the caller.
 * @param timeout_ms Millisecond timeout, -1 for indefinite, or nonnegative.
 * @return Event count, zero on timeout, or a negative errno/block token.
 */
int64_t syscall_epoll_wait(uint64_t epfd_arg, uint64_t events_ptr,
                                  uint64_t maxevents_arg, int64_t timeout_ms)
{
    struct task *task = sched_current_task();
    struct task_epoll *epoll;
    kernel_poll_wait_remove(task);
    if (!task || epfd_arg > INT32_MAX || maxevents_arg > UINT32_MAX)
        return -RELIEFOS_EBADF;
    struct task_file *file = task_file_for_io(task, (int)epfd_arg);
    if (!file || !(file->flags & TASK_FILE_FLAG_EPOLL) || !file->aux)
        return -RELIEFOS_EBADF;
    epoll = (struct task_epoll *)(uintptr_t)file->aux;
    kernel_wait_queue_remove(&epoll->waiters, task);
    return syscall_epoll_wait_common(task, epoll, events_ptr, (uint32_t)maxevents_arg, timeout_ms);
}

/**
 * @brief Apply epoll_pwait2's timespec timeout and signal-mask validation.
 * @param epfd Epoll descriptor number.
 * @param events Writable output event array.
 * @param maxevents Output event capacity.
 * @param timeout Optional Linux timespec pointer; null means indefinite.
 * @param sigmask Optional signal-mask pointer, currently unsupported.
 * @param sigsetsize Signal-mask byte size.
 * @return Event count, zero on timeout, or a negative Linux errno.
 */
int64_t syscall_epoll_pwait2(uint64_t epfd, uint64_t events, uint64_t maxevents,
                                    uint64_t timeout, uint64_t sigmask, uint64_t sigsetsize)
{
    int64_t timeout_ms = -1;
    if (sigmask) {
        if (sigsetsize != sizeof(uint64_t)) return -RELIEFOS_EINVAL;
        int prep=epoll_prepare_user(sched_current_task(),sigmask,sizeof(uint64_t),false);
        if(prep==KERNEL_SYSCALL_SWAP_CONTENDED)return prep;
        if (prep || !user_range_ok(sigmask, sizeof(uint64_t)))
            return -RELIEFOS_EINVAL;
        /* Atomic temporary signal masks are not yet exposed by the scheduler. */
        return -RELIEFOS_ENOSYS;
    }
    if (timeout) {
        struct linux_timespec value;
        int prep=epoll_prepare_user(sched_current_task(),timeout,sizeof(value),false);
        if(prep)return prep;
        if (!user_range_ok(timeout, sizeof(value))) return -RELIEFOS_EFAULT;
        value = *(const struct linux_timespec *)(uintptr_t)timeout;
        if (value.tv_sec < 0 || value.tv_nsec < 0 || value.tv_nsec >= 1000000000LL)
            return -RELIEFOS_EINVAL;
        if (value.tv_sec > INT64_MAX / 1000) timeout_ms = INT64_MAX;
        else timeout_ms = value.tv_sec * 1000 + (value.tv_nsec + 999999) / 1000000;
    }
    return syscall_epoll_wait(epfd, events, maxevents, timeout_ms);
}
