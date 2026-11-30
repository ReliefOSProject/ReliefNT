#include "../internal.h"
#include <reliefnt/swap.h>

static struct task_timerfd *task_timerfd_for_fd(struct task *task, int fd);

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

static struct task_timerfd *task_timerfd_for_fd(struct task *task, int fd)
{
    struct task_file *file = task_file_for_io(task, fd);
    if (!file || !(file->flags & TASK_FILE_FLAG_TIMERFD) || !file->aux) return NULL;
    return (struct task_timerfd *)(uintptr_t)file->aux;
}

void task_timerfd_update(struct task_timerfd *timer)
{
    uint64_t now = time_ticks();
    if (!timer || !timer->expiry_tick || timer->expiry_tick > now) return;
    if (!timer->interval_ticks) {
        timer->expirations = 1;
        timer->expiry_tick = 0;
        return;
    }
    uint64_t periods = (now - timer->expiry_tick) / timer->interval_ticks + 1;
    if (UINT64_MAX - timer->expirations < periods) timer->expirations = UINT64_MAX;
    else timer->expirations += periods;
    timer->expiry_tick += periods * timer->interval_ticks;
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
    struct storage_node node = {.type = RELIEFOS_FS_TYPE_DEVICE,
                                .flags = STORAGE_NODE_FLAG_DEV_NODE,
                                .first_cluster = 0};
    struct task_timerfd *timer;
    struct task_file *file;
    int fd;
    if (!task || (clockid != LINUX_CLOCK_REALTIME && clockid != LINUX_CLOCK_MONOTONIC &&
                  clockid != LINUX_CLOCK_BOOTTIME) ||
        (flags & ~(TFD_CLOEXEC | TFD_NONBLOCK))) return -RELIEFOS_EINVAL;
    timer = kernel_malloc(sizeof(*timer));
    if (!timer) return -RELIEFOS_ENOMEM;
    *timer = (struct task_timerfd){.clockid = (int32_t)clockid, .flags = flags};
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
    struct task_timerfd *timer = task_timerfd_for_fd(task, (int)fd_arg);
    struct linux_itimerspec value, old = {0};
    uint64_t initial, interval;
    if (!timer) return -RELIEFOS_EBADF;
    if (flags & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) return -RELIEFOS_EINVAL;
#ifdef CONFIG_SWAP
    if(task && task->lookup_scope.armed) {
        struct task_user_text snapshot={0};
        int prep=task_lookup_user_bytes(task,value_ptr,sizeof(value),&snapshot);
        if(prep)return prep;
        __builtin_memcpy(&value,snapshot.text,sizeof(value));
    } else
#endif
    {
    int prep = timerfd_prepare_user(task, value_ptr, sizeof(value), false);
    if (prep) return prep;
    if (!user_range_ok(value_ptr, sizeof(value))) return -RELIEFOS_EFAULT;
    __builtin_memcpy(&value,(const void *)(uintptr_t)value_ptr,sizeof(value));
    }
    if (value.it_value.tv_sec < 0 || value.it_value.tv_nsec < 0 || value.it_value.tv_nsec >= 1000000000LL ||
        value.it_interval.tv_sec < 0 || value.it_interval.tv_nsec < 0 || value.it_interval.tv_nsec >= 1000000000LL)
        return -RELIEFOS_EINVAL;
    if (old_ptr && timerfd_prepare_user(task, old_ptr, sizeof(old), true) ==
                       KERNEL_SYSCALL_SWAP_CONTENDED)
        return KERNEL_SYSCALL_SWAP_CONTENDED;
    task_timerfd_update(timer);
    if (timer->expiry_tick) {
        uint64_t remaining = timer->expiry_tick > time_ticks() ? timer->expiry_tick - time_ticks() : 0;
        old.it_value.tv_sec = (int64_t)(remaining / RELIEFNT_TICK_HZ);
        old.it_value.tv_nsec = (int64_t)((remaining % RELIEFNT_TICK_HZ) * (1000000000ULL / RELIEFNT_TICK_HZ));
    }
    old.it_interval.tv_sec = (int64_t)(timer->interval_ticks / RELIEFNT_TICK_HZ);
    old.it_interval.tv_nsec = (int64_t)((timer->interval_ticks % RELIEFNT_TICK_HZ) * (1000000000ULL / RELIEFNT_TICK_HZ));
    if (!value.it_value.tv_sec && !value.it_value.tv_nsec) {
        initial = 0;
    } else if (flags & TFD_TIMER_ABSTIME) {
        struct linux_timespec now = {0};
        if (time_clock_get(timer->clockid, &now) < 0) return -RELIEFOS_EINVAL;
        if (value.it_value.tv_sec < now.tv_sec ||
            (value.it_value.tv_sec == now.tv_sec && value.it_value.tv_nsec <= now.tv_nsec)) {
            initial = 1;
        } else {
            uint64_t sec = (uint64_t)(value.it_value.tv_sec - now.tv_sec);
            int64_t nsec = value.it_value.tv_nsec - now.tv_nsec;
            if (nsec < 0) { --sec; nsec += 1000000000LL; }
            initial = sec * RELIEFNT_TICK_HZ + ((uint64_t)nsec + 9999999ULL) / 10000000ULL;
        }
    } else {
        initial = (uint64_t)value.it_value.tv_sec * RELIEFNT_TICK_HZ +
                  ((uint64_t)value.it_value.tv_nsec + 9999999ULL) / 10000000ULL;
    }
    interval = (uint64_t)value.it_interval.tv_sec * RELIEFNT_TICK_HZ +
               ((uint64_t)value.it_interval.tv_nsec + 9999999ULL) / 10000000ULL;
    timer->interval_ticks = interval;
    timer->expirations = 0;
    timer->expiry_tick = initial ? time_ticks() + initial : 0;
    if (old_ptr) {
        if (!user_range_writable(old_ptr, sizeof(old))) return -RELIEFOS_EFAULT;
        __builtin_memcpy((void *)(uintptr_t)old_ptr,&old,sizeof(old));
    }
    return 0;
}

int64_t syscall_timerfd_gettime(uint64_t fd_arg, uint64_t value_ptr)
{
    struct task *task = sched_current_task();
    struct task_timerfd *timer = task_timerfd_for_fd(task, (int)fd_arg);
    struct linux_itimerspec value = {0};
    if (!timer) return -RELIEFOS_EBADF;
    int prep = timerfd_prepare_user(task, value_ptr, sizeof(value), true);
    if (prep) return prep;
    if (!user_range_writable(value_ptr, sizeof(value))) return -RELIEFOS_EFAULT;
    task_timerfd_update(timer);
    if (timer->expiry_tick) {
        uint64_t remaining = timer->expiry_tick > time_ticks() ? timer->expiry_tick - time_ticks() : 0;
        value.it_value.tv_sec = (int64_t)(remaining / RELIEFNT_TICK_HZ);
        value.it_value.tv_nsec = (int64_t)((remaining % RELIEFNT_TICK_HZ) * (1000000000ULL / RELIEFNT_TICK_HZ));
    }
    value.it_interval.tv_sec = (int64_t)(timer->interval_ticks / RELIEFNT_TICK_HZ);
    value.it_interval.tv_nsec = (int64_t)((timer->interval_ticks % RELIEFNT_TICK_HZ) * (1000000000ULL / RELIEFNT_TICK_HZ));
    *(struct linux_itimerspec *)(uintptr_t)value_ptr = value;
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
