/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/capability.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/futex.h>
#include "tty.h"

/** @brief Pin the calling process's controlling terminal, if any. */
struct tty_struct *get_current_tty(void)
{
    struct task_struct *task = sched_current_task();
    return task && task->signal ? tty_kref_get(task->signal->tty) : NULL;
}
EXPORT_SYMBOL_GPL(get_current_tty);

/** @brief Obtain a reference to the current foreground process group. */
struct pid *tty_get_pgrp(struct tty_struct *tty)
{
    unsigned long flags;
    spin_lock_irqsave(&tty->ctrl.lock, flags);
    struct pid *pgrp = get_pid(tty->ctrl.pgrp);
    spin_unlock_irqrestore(&tty->ctrl.lock, flags);
    return pgrp;
}
EXPORT_SYMBOL_GPL(tty_get_pgrp);

static void signal_group(struct pid *group, int sig)
{
    if (pid_task(group, PIDTYPE_PGID)) sched_signal_kernel_group(pid_nr(group), sig);
}

void tty_signal(struct tty_struct *tty, int sig)
{
    struct pid *group = tty_get_pgrp(tty);
    signal_group(group, sig);
    put_pid(group);
}

int __tty_check_change(struct tty_struct *tty, int sig)
{
    struct task_struct *task = sched_current_task();
    if (!task || !task->signal || task->signal->tty != tty) return 0;
    struct pid *fg = tty_get_pgrp(tty);
    struct pid *own = task_pgrp(task);
    bool background = fg && own && fg != own;
    put_pid(fg);
    if (!background) return 0;

    if ((task->blocked_signals & (1ULL << (sig - 1))) ||
        sched_task_actions(task)[sig].handler == 1)
        return sig == 21 ? -EIO : 0;
    if (sched_process_group_orphaned(pid_nr(own))) return -EIO;
    signal_group(own, sig);
    return KERNEL_SYSCALL_BLOCKED;
}

/** @brief Check whether a terminal state change would cause SIGTTOU. */
int tty_check_change(struct tty_struct *tty)
{
    return __tty_check_change(tty, 22);
}
EXPORT_SYMBOL(tty_check_change);

int tty_do_resize(struct tty_struct *tty, struct winsize *ws)
{
    mutex_lock(&tty->winsize_mutex);
    if (__builtin_memcmp(&tty->winsize, ws, sizeof(*ws))) {
        tty->winsize = *ws;
        if (tty->link) tty->link->winsize = *ws;
        tty_signal(tty, 28);
    }
    mutex_unlock(&tty->winsize_mutex);
    return 0;
}

/* Ownership changes are serialized with task exit. Keep the session and
 * foreground references paired for readers outside the task context. */
static void tty_set_session(struct tty_struct *tty, struct pid *sid, struct pid *pgrp)
{
    unsigned long flags;
    spin_lock_irqsave(&tty->ctrl.lock, flags);
    struct pid *old_sid = tty->ctrl.session, *old_group = tty->ctrl.pgrp;
    tty->ctrl.session = get_pid(sid);
    tty->ctrl.pgrp = get_pid(pgrp);
    spin_unlock_irqrestore(&tty->ctrl.lock, flags);
    put_pid(old_sid);
    put_pid(old_group);
}

void tty_clear_session(struct tty_struct *tty)
{
    if (!tty->ctrl.session && !tty->ctrl.pgrp) return;
    session_clear_tty(tty);
    tty_set_session(tty, NULL, NULL);
}

static int tiocsctty(struct tty_struct *tty, struct file *file, int arg)
{
    struct task_struct *task = sched_current_task();
    if (!task || !task->signal || !task_session(task) ||
        task_session(task) != task_tgid(task)) return -EPERM;
    if (tty->ctrl.session == task_session(task)) return 0;
    if (task->signal->tty) return -EPERM;
    if (!(file->f_mode & FMODE_READ) && !capable(CAP_SYS_ADMIN)) return -EPERM;
    if (tty->ctrl.session) {
        if (arg != 1 || !capable(CAP_SYS_ADMIN)) return -EPERM;
        session_clear_tty(tty);
    }
    tty_set_session(tty, task_session(task), task_pgrp(task));
    put_pid(task->signal->tty_old_pgrp);
    task->signal->tty_old_pgrp = NULL;
    task->signal->tty = tty_kref_get(tty);
    return 0;
}

void tty_open_proc_set_tty(struct file *file, struct tty_struct *tty)
{
    if ((file->f_mode & FMODE_READ) && !tty->ctrl.session)
        (void)tiocsctty(tty, file, 0);
}

void tty_hangup_session(struct tty_struct *tty)
{
    struct pid *sid = get_pid(tty->ctrl.session);
    if (!sid) return;
    struct task_struct *leader = pid_task(sid, PIDTYPE_TGID);
    if (leader && leader->signal && leader->signal->tty == tty) {
        put_pid(leader->signal->tty_old_pgrp);
        leader->signal->tty_old_pgrp = tty_get_pgrp(tty);
    }
    tty_clear_session(tty);
    if (leader) {
        sched_signal_user_process(pid_nr(sid), 1);
        sched_signal_user_process(pid_nr(sid), 18);
    }
    put_pid(sid);
}

static void disassociate_ctty(struct task_struct *task, bool on_exit)
{
    struct signal_struct *sig = task->signal;
    struct tty_struct *tty = tty_kref_get(sig->tty);
    if (task_session(task) == task_tgid(task)) {
        struct pid *group = tty ? tty_get_pgrp(tty) : get_pid(sig->tty_old_pgrp);
        put_pid(sig->tty_old_pgrp);
        sig->tty_old_pgrp = NULL;
        if (tty) tty_clear_session(tty);
        signal_group(group, 1);
        if (!on_exit || !tty) signal_group(group, 18);
        put_pid(group);
    } else if (!on_exit && tty) {
        sig->tty = NULL;
        tty_kref_put(tty);
    }
    tty_kref_put(tty);
}

/** @brief Disassociate a session leader on the last thread's exit. */
void tty_exit_session(struct task_struct *task)
{
    vt_pid_exit(sched_task_tgid(task));
    if (task->signal && task_session(task) == task_tgid(task))
        disassociate_ctty(task, true);
}

static int tiocspgrp(struct tty_struct *tty, int __user *arg)
{
    int rc = tty_check_change(tty);
    if (rc) return rc == -EIO ? -ENOTTY : rc;
    int nr;
    if (get_user(nr, arg)) return -EFAULT;
    if (nr < 0) return -EINVAL;
    struct task_struct *task = sched_current_task();
    if (!task || !task->signal || task->signal->tty != tty ||
        tty->ctrl.session != task_session(task)) return -ENOTTY;
    struct pid *group = find_vpid(nr);
    if (!group) return -ESRCH;
    struct task_struct *member = pid_task(group, PIDTYPE_PGID);
    if (!member) member = pid_task(group, PIDTYPE_PID);
    if (task_session(member) != task_session(task)) return -EPERM;
    tty_set_session(tty, task_session(task), group);
    return 0;
}

int tty_jobctrl_ioctl(struct tty_struct *tty, struct tty_struct *real_tty, struct file *file,
                      unsigned int cmd, unsigned long arg)
{
    struct task_struct *task = sched_current_task();
    bool controlling = task && task->signal && task->signal->tty == tty;
    switch (cmd) {
    case TIOCNOTTY:
        if (!controlling) return -ENOTTY;
        disassociate_ctty(task, false);
        return 0;
    case TIOCSCTTY:
        return tiocsctty(real_tty, file, (int)arg);
    case TIOCGPGRP: case TIOCGSID: {
        if (tty == real_tty && !controlling) return -ENOTTY;
        unsigned long flags;
        spin_lock_irqsave(&real_tty->ctrl.lock, flags);
        struct pid *pid = get_pid(cmd == TIOCGSID ? real_tty->ctrl.session : real_tty->ctrl.pgrp);
        spin_unlock_irqrestore(&real_tty->ctrl.lock, flags);
        if (cmd == TIOCGSID && !pid) return -ENOTTY;
        int nr = pid_vnr(pid);
        put_pid(pid);
        return put_user(nr, (int __user *)arg);
    }
    case TIOCSPGRP:
        return tiocspgrp(real_tty, (int __user *)arg);
    default:
        return -ENOIOCTLCMD;
    }
}
