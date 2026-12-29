/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/proc_stats.h>

/** @brief Emit a Linux timerfd duration as a seconds/nanoseconds pair.
 * @param s Required output. @param value Remaining duration or interval.
 * No allocation, timer update, or reference ownership change.
 */
static void proc_timer_duration(struct text_stream *s, struct linux_timespec value)
{
    text_string(s, "(");
    text_unsigned(s, value.tv_sec);
    text_string(s, ", ");
    text_unsigned(s, value.tv_nsec);
    text_string(s, ")\n");
}

/** @brief Emit eventfd, timerfd and epoll metadata from the canonical OFD.
 * @param file Borrowed live description. @param s Required streaming output.
 * @return Zero or backing getattr errno; task execution ownership is required.
 * Does not consume readiness, expire timers, expose pointers, or retain targets.
 */
int proc_fd_details(struct task_file *file, struct text_stream *s)
{
    if (file->kind == TASK_FILE_KIND_PIDFD) {
        const struct task *target = sched_task_identity_task((void *)(uintptr_t)file->aux);
        long pid = target && !(target->pid != sched_task_tgid(target) &&
            target->state == TASK_EXITED && (target->flags & TASK_FLAG_RESOURCES_RELEASED))
            ? (long)target->pid : -1;
        text_string(s, "Pid:\t");
        text_signed(s, pid);
        text_string(s, "\n");
        return 0;
    }
    if (file->flags & TASK_FILE_FLAG_EVENTFD) {
        text_string(s, "eventfd-count: ");
        text_hex(s, __atomic_load_n(&file->aux, __ATOMIC_ACQUIRE), 16);
        text_string(s, "\neventfd-semaphore: ");
        text_unsigned(s, file->aux2);
        text_string(s, "\n");
    }
    if ((file->flags & TASK_FILE_FLAG_TIMERFD) && file->aux) {
        const struct task_timerfd *t = (const void *)(uintptr_t)file->aux;
        struct linux_itimerspec value;
        uint64_t expirations = task_timerfd_info(t, &value);
        text_string(s, "clockid: ");
        text_signed(s, t->clockid);
        text_string(s, "\nticks: ");
        text_unsigned(s, expirations);
        text_string(s, "\nsettime flags: 0");
        text_unsigned(s, t->settime_flags);
        text_string(s, "\nit_value: ");
        proc_timer_duration(s, value.it_value);
        text_string(s, "it_interval: ");
        proc_timer_duration(s, value.it_interval);
    }
    if ((file->flags & TASK_FILE_FLAG_EPOLL) && file->aux) {
        const struct task_epoll *epoll = (const void *)(uintptr_t)file->aux;
        for (uint32_t i = 0; i < epoll->entries; ++i) {
            const struct task_epoll_entry *item = &epoll->item[i];
            if (!item->active || !item->watch)
                continue;
            const struct task_file *target = item->watch->file;
            const struct vfs_path *path = target             ? &target->path_ref
                                          : item->watch->pty ? &item->watch->pty->path_ref
                                                             : NULL;
            uint64_t ino = target ? target->socket_ino : 0, device = 0;
            if (path && path->mount) {
                struct linux_stat_abi st;
                int rc = vfs_path_stat(path, &st);
                if (rc)
                    return rc;
                ino = st.st_ino;
                device = st.st_dev;
            }
            text_string(s, "tfd: ");
            text_signed(s, item->fd);
            text_string(s, " events: ");
            text_hex(s, item->events, 8);
            text_string(s, " data: ");
            text_hex(s, item->data, 16);
            text_string(s, " pos: ");
            text_unsigned(s, target ? target->filp.f_pos : 0);
            text_string(s, " ino: ");
            text_hex(s, ino, 16);
            text_string(s, " sdev: ");
            text_hex(s, device, 16);
            text_string(s, "\n");
        }
    }
    return 0;
}
