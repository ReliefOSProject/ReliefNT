#include "../internal.h"
#include <reliefnt/swap.h>

#define TIMERFD_NS_PER_SEC 1000000000ULL

/** @brief Prepare a bounded timer operand at the outer syscall boundary.
 * @param task Current owner. @param address User operand. @param size Bytes.
 * @param writing True for output. @return Zero, EFAULT, or private contention.
 * No pending timer state changes until a contention retry can be scheduled.
 */
static int timerfd_prepare_user(struct task *task, uint64_t address, uint64_t size,
                                bool writing)
{
    int rc = swap_prepare_user_range(task, address, size, writing);
    if (rc == SWAP_STORAGE_CONTENDED) return KERNEL_SYSCALL_SWAP_CONTENDED;
    return rc < 0 ? -RELIEFOS_EFAULT : 0;
}


int64_t syscall_eventfd_create(uint64_t initial, uint32_t flags)
{
    struct task *task = sched_current_task();
    struct storage_node node = {
        .type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE,
        .first_cluster = 0,
    };
    struct task_file *file;
    int fd;
    if (!task || initial > UINT64_MAX - 1ULL ||
        (flags & ~(LINUX_EFD_SEMAPHORE | LINUX_EFD_CLOEXEC | LINUX_EFD_NONBLOCK))) {
        return -RELIEFOS_EINVAL;
    }
    fd = alloc_task_fd(task, &node,
                       TASK_FILE_FLAG_EVENTFD | RELIEFOS_O_RDWR |
                       (flags & (LINUX_EFD_CLOEXEC | LINUX_EFD_NONBLOCK)), NULL);
    if (fd < 0) return fd;
    file = task_file_for_fd(task, fd);
    if (!file) return -RELIEFOS_EMFILE;
    file->aux = initial;
    file->aux2 = (flags & LINUX_EFD_SEMAPHORE) != 0;
    return fd;
}

/** @brief Borrow the timer from a live descriptor or report the Linux fd error. */
static int timerfd_get(struct task *task, int fd, struct task_timerfd **out)
{
    struct task_file *file = task_file_for_io(task, fd);
    if (!file) return task_pty_for_io(task, fd) ? -LINUX_EINVAL : -LINUX_EBADF;
    if (file->flags & TASK_FILE_FLAG_PATH) return -LINUX_EBADF;
    if (!(file->flags & TASK_FILE_FLAG_TIMERFD)) return -LINUX_EINVAL;
    if (!file->aux) return -LINUX_EBADF;
    *out = (struct task_timerfd *)(uintptr_t)file->aux;
    return 0;
}

/** @brief Convert a validated nonnegative timespec to Linux's saturated ktime. */
static uint64_t timerfd_ns(struct linux_timespec value)
{
    if ((uint64_t)value.tv_sec > INT64_MAX / TIMERFD_NS_PER_SEC)
        return INT64_MAX;
    uint64_t ns = (uint64_t)value.tv_sec * TIMERFD_NS_PER_SEC;
    if ((uint64_t)value.tv_nsec > INT64_MAX - ns) return INT64_MAX;
    return ns + (uint64_t)value.tv_nsec;
}

/** @brief Convert a timer duration to its native userspace representation. */
static struct linux_timespec timerfd_timespec(uint64_t ns)
{
    return (struct linux_timespec){ns / TIMERFD_NS_PER_SEC, ns % TIMERFD_NS_PER_SEC};
}

/** @brief Read the deadline clock and, for realtime, its step sequence. */
static uint64_t timerfd_now(int32_t clock, uint64_t *sequence)
{
    struct linux_timespec now = {0};
    if (clock == LINUX_CLOCK_REALTIME)
        *sequence = time_realtime_snapshot(&now);
    else
        time_clock_get(clock, &now);
    return timerfd_ns(now);
}

/** @brief Latch readiness using an atomic sample of realtime and its changes. */
static uint64_t timerfd_sample(struct task_timerfd *timer)
{
    uint64_t sequence = 0;
    uint64_t now = timerfd_now(timer->deadline_clock, &sequence);
    if (timer->cancel_on_set && timer->realtime_sequence != sequence) {
        timer->realtime_sequence = sequence;
        timer->canceled = true;
        ++timer->event_generation;
    }
    if (timer->expiry_ns && timer->expiry_ns <= now && !timer->expired) {
        timer->expired = true;
        if (timer->expirations != UINT64_MAX) ++timer->expirations;
        ++timer->event_generation;
    }
    return now;
}

/** @brief Sample expiry and cancellation for poll under execution ownership.
 * @param timer Borrowed timer or NULL.
 */
void task_timerfd_update(struct task_timerfd *timer)
{
    if (timer) timerfd_sample(timer);
}

/** @brief Advance a periodic timer at read/gettime, accounting for missed periods. */
static void timerfd_forward(struct task_timerfd *timer, uint64_t now)
{
    if (!timer->expired) return;
    timer->expired = false;
    if (!timer->interval_ns) {
        timer->expiry_ns = 0;
        return;
    }
    if (timer->expiry_ns > now) {
        /* A realtime step can move an already observed expiry into the future. */
        --timer->expirations;
        return;
    }
    uint64_t elapsed = now - timer->expiry_ns;
    uint64_t extra = elapsed / timer->interval_ns;
    uint64_t remaining = timer->interval_ns - elapsed % timer->interval_ns;
    timer->expirations = extra > UINT64_MAX - timer->expirations
        ? UINT64_MAX : timer->expirations + extra;
    timer->expiry_ns = remaining > INT64_MAX - now ? INT64_MAX : now + remaining;
}

/** @brief Consume a cancellation or expiry under execution ownership.
 * @param timer Borrowed timer or NULL. @param out Writable native expiry count.
 * @return Eight bytes, a zero-length read after a backwards step, or negative errno.
 */
int task_timerfd_take(struct task_timerfd *timer, uint64_t *out)
{
    if (!timer) return -LINUX_EBADF;
    uint64_t now = timerfd_sample(timer);
    if (timer->canceled) {
        if (timer->expired) timer->expiry_ns = 0;
        timer->canceled = false;
        timer->expired = false;
        timer->expirations = 0;
        return -LINUX_ECANCELED;
    }
    if (!timer->expirations) return -LINUX_EAGAIN;
    timerfd_forward(timer, now);
    *out = timer->expirations;
    timer->expirations = 0;
    return *out ? sizeof(*out) : 0;
}

/** @brief Format the sampled remaining time and configured interval. */
static void timerfd_remaining(const struct task_timerfd *timer, uint64_t now,
                              struct linux_itimerspec *value)
{
    value->it_value = timerfd_timespec(timer->expiry_ns > now ? timer->expiry_ns - now : 0);
    value->it_interval = timerfd_timespec(timer->interval_ns);
}

/** @brief Report timer state for fdinfo without consuming pending notifications.
 * @param timer Borrowed canonical timer. @param value Writable times.
 * @return Count of pending notifications at the sampled time.
 */
uint64_t task_timerfd_info(const struct task_timerfd *timer, struct linux_itimerspec *value)
{
    struct task_timerfd snapshot = *timer;
    uint64_t now = timerfd_sample(&snapshot);
    timerfd_remaining(&snapshot, now, value);
    return snapshot.expirations + (snapshot.canceled && snapshot.expirations < UINT64_MAX);
}

/**
 * @brief Create an independent REALTIME, MONOTONIC or BOOTTIME timer descriptor.
 * @param clockid Linux clock used to interpret absolute deadlines.
 * @param flags TFD_CLOEXEC and TFD_NONBLOCK descriptor options.
 * @return New descriptor or negative validation, allocation or descriptor errno.
 */
int64_t syscall_timerfd_create(uint64_t clockid, uint32_t flags)
{
    struct task *task = sched_current_task();
    int32_t clock = (int32_t)clockid;
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_DEVICE,
                                .flags = STORAGE_NODE_FLAG_DEV_NODE,
                                .first_cluster = 0};
    struct task_timerfd *timer;
    struct task_file *file;
    int fd;
    if (!task || (clock != LINUX_CLOCK_REALTIME && clock != LINUX_CLOCK_MONOTONIC &&
                  clock != LINUX_CLOCK_BOOTTIME) ||
        (flags & ~(TFD_CLOEXEC | TFD_NONBLOCK))) return -RELIEFOS_EINVAL;
    timer = kernel_malloc(sizeof(*timer));
    if (!timer) return -RELIEFOS_ENOMEM;
    *timer = (struct task_timerfd){.clockid = clock, .deadline_clock = clock};
    fd = alloc_task_fd(task, &node, TASK_FILE_FLAG_TIMERFD | RELIEFOS_O_RDWR |
                       (flags & (TFD_CLOEXEC | TFD_NONBLOCK)), NULL);
    if (fd < 0) { kernel_free(timer); return fd; }
    file = task_file_for_fd(task, fd);
    if (!file) { kernel_free(timer); return -RELIEFOS_EMFILE; }
    file->aux = (uint64_t)(uintptr_t)timer;
    return fd;
}

/**
 * @brief Arm or disarm a timer using a relative or selected-clock deadline.
 * @param fd_arg Timer descriptor retained by the syscall entry when admitted.
 * @param flags TFD_TIMER_ABSTIME and TFD_TIMER_CANCEL_ON_SET request bits.
 * @param value_ptr User specification address; a zero it_value disarms the timer.
 * @param old_ptr Optional user output address for the previous specification.
 * @return Zero, negative errno or private page-in contention before mutation.
 */
int64_t syscall_timerfd_settime(uint64_t fd_arg, uint32_t flags,
                                       uint64_t value_ptr, uint64_t old_ptr)
{
    struct task *task = sched_current_task();
    struct task_timerfd *timer;
    struct linux_itimerspec value, old;
#ifdef CONFIG_SWAP
    if (task && task->lookup_scope.armed) {
        struct task_user_text snapshot = {0};
        int prep = task_lookup_user_bytes(task, value_ptr, sizeof(value), &snapshot);
        if (prep) return prep;
        __builtin_memcpy(&value, snapshot.text, sizeof(value));
    } else
#endif
    {
        int prep = timerfd_prepare_user(task, value_ptr, sizeof(value), false);
        if (prep) return prep;
        if (!user_range_ok(value_ptr, sizeof(value))) return -LINUX_EFAULT;
        __builtin_memcpy(&value, (const void *)(uintptr_t)value_ptr, sizeof(value));
    }
    if ((flags & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) ||
        value.it_value.tv_sec < 0 || value.it_value.tv_nsec < 0 ||
        (uint64_t)value.it_value.tv_nsec >= TIMERFD_NS_PER_SEC ||
        value.it_interval.tv_sec < 0 || value.it_interval.tv_nsec < 0 ||
        (uint64_t)value.it_interval.tv_nsec >= TIMERFD_NS_PER_SEC)
        return -LINUX_EINVAL;
    int error = timerfd_get(task, (int)fd_arg, &timer);
    if (error) return error;
    if (old_ptr && timerfd_prepare_user(task, old_ptr, sizeof(old), true) ==
                       KERNEL_SYSCALL_SWAP_CONTENDED)
        return KERNEL_SYSCALL_SWAP_CONTENDED;

    uint64_t old_now = timerfd_sample(timer);
    timerfd_forward(timer, old_now);
    timerfd_remaining(timer, old_now, &old);

    bool absolute = (flags & TFD_TIMER_ABSTIME) != 0;
    bool cancel_on_set = absolute && timer->clockid == LINUX_CLOCK_REALTIME &&
                         (flags & TFD_TIMER_CANCEL_ON_SET);
    int32_t deadline_clock = timer->clockid;
    if (!absolute && deadline_clock == LINUX_CLOCK_REALTIME)
        deadline_clock = LINUX_CLOCK_MONOTONIC;
    uint64_t sequence = 0;
    uint64_t now = timerfd_now(deadline_clock, &sequence);
    uint64_t expiry = timerfd_ns(value.it_value);
    if (expiry && !absolute)
        expiry = expiry > INT64_MAX - now ? INT64_MAX : now + expiry;
    bool canceled = cancel_on_set && timer->cancel_on_set &&
                    (timer->canceled || timer->realtime_sequence != sequence);
    timer->deadline_clock = deadline_clock;
    timer->realtime_sequence = sequence;
    timer->cancel_on_set = cancel_on_set;
    timer->canceled = canceled && !expiry;
    timer->expired = false;
    timer->interval_ns = timerfd_ns(value.it_interval);
    timer->expirations = 0;
    timer->expiry_ns = expiry;
    kernel_poll_readiness_notify();
    if (canceled && expiry) return -LINUX_ECANCELED;
    timer->settime_flags = flags;
    if (old_ptr) {
        if (!user_range_writable(old_ptr, sizeof(old))) return -LINUX_EFAULT;
        __builtin_memcpy((void *)(uintptr_t)old_ptr, &old, sizeof(old));
    }
    return 0;
}

/** @brief Return the remaining time and interval without consuming readiness.
 * @param fd_arg Timer fd. @param value_ptr Writable struct linux_itimerspec.
 * @return Zero, negative errno, or private swap contention before mutation.
 */
int64_t syscall_timerfd_gettime(uint64_t fd_arg, uint64_t value_ptr)
{
    struct task *task = sched_current_task();
    struct task_timerfd *timer;
    struct linux_itimerspec value;
    int error = timerfd_get(task, (int)fd_arg, &timer);
    if (error) return error;
    int prep = timerfd_prepare_user(task, value_ptr, sizeof(value), true);
    if (prep) return prep;
    if (!user_range_writable(value_ptr, sizeof(value))) return -LINUX_EFAULT;
    uint64_t now = timerfd_sample(timer);
    timerfd_forward(timer, now);
    timerfd_remaining(timer, now, &value);
    __builtin_memcpy((void *)(uintptr_t)value_ptr, &value, sizeof(value));
    return 0;
}

/**
 * @brief Create an anonymous shared file while preserving resource failure errors.
 * @param name_ptr User address of a diagnostic name, empty or at most 249 bytes.
 * @param flags Supported MFD creation flags.
 * @return A new descriptor or negative validation, descriptor or backing-store errno.
 * Failed attachment or sizing releases the unpublished descriptor under execution ownership.
 */
int64_t syscall_memfd_create(uint64_t name_ptr, uint32_t flags)
{
    struct task *task = sched_current_task();
    struct storage_node node = {
        .type = RELIEFOS_FS_TYPE_DEVICE,
        .flags = STORAGE_NODE_FLAG_DEV_NODE,
        .first_cluster = STORAGE_DEV_KIND_SHM,
    };
    struct task_file *file;
    char name[250];
    int fd;
    int ret;
    if (!task ||
        (flags & ~(LINUX_MFD_CLOEXEC | LINUX_MFD_ALLOW_SEALING)))
        return -RELIEFOS_EINVAL;
#ifdef CONFIG_SWAP
    if(task->lookup_scope.armed) {
        struct task_user_text text={0};
        ret=task_lookup_user_text(task,name_ptr,sizeof(name),false,&text);
        if(!ret) {
            size_t i=0;do{name[i]=text.text[i];}while(name[i++] && i<sizeof(name));
        }
    } else
#endif
        ret = copy_user_path(name, sizeof(name), name_ptr);
    if (ret) return ret == -RELIEFOS_ENAMETOOLONG ? -RELIEFOS_EINVAL : ret;
    size_t length = 0;
    while (name[length]) ++length;
    fd = alloc_task_fd(task, &node, RELIEFOS_O_RDWR, NULL);
    if (fd < 0) return fd;
    file = task_file_for_fd(task, fd);
    if (!file) return -RELIEFOS_ENOMEM;
    ret = task_shm_attach(file, flags);
    if (ret < 0) {
        task_discard_file_fd(task, fd);
        return ret;
    }
    ret = task_shm_truncate(file, 0);
    if (ret < 0) {
        task_discard_file_fd(task, fd);
        return ret;
    }
    if (flags & LINUX_MFD_CLOEXEC) file->fd_flags = RELIEFOS_FD_CLOEXEC;
    ret=task_shm_set_name(file,name,length);
    if(ret){task_discard_file_fd(task,fd);return ret;}
    return fd;
}
