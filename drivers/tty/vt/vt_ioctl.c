/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/capability.h>
#include <linux/compiler.h>
#include <linux/kbd_kern.h>
#include <linux/sched/signal.h>
#include <linux/uaccess.h>
#include <linux/vt_kern.h>
#include <linux/wait.h>
#include <reliefnt/console.h>
#include <reliefnt/wait.h>
#include "../tty.h"

#if defined(CONFIG_DRM) || defined(CONFIG_DRM_MODULE)
#include <drm/drm_client.h>
#include <drm/drm_drv.h>
extern struct class *drm_class;

static int restore_display(struct device *kdev, void *data)
{
    (void)data;
    if (MAJOR(kdev->devt) != DRM_MAJOR) return 0;
    struct drm_minor *minor = dev_get_drvdata(kdev);
    if (!minor || minor->type != DRM_MINOR_PRIMARY || !minor->dev->registered) return 0;
    const struct file_operations *ops = fops_get(minor->dev->driver->fops);
    if (ops) {
        drm_client_dev_restore(minor->dev);
        fops_put(ops);
    }
    return 0;
}
#endif

static void vt_restore_console(void)
{
#if defined(CONFIG_DRM) || defined(CONFIG_DRM_MODULE)
    if (drm_class) class_for_each_device(drm_class, NULL, NULL, restore_display);
#endif
}

bool vt_dont_switch;
static int want_console = -1;
static DECLARE_WAIT_QUEUE_HEAD(vt_event_waitqueue);
static LIST_HEAD(vt_events);
static DEFINE_SPINLOCK(vt_event_lock);

struct vt_event_wait {
    struct list_head list;
    struct vt_event event;
    bool done;
};

/** @brief Complete all matching VT event requests with one-based console numbers. */
void vt_event_post(unsigned int event, unsigned int old, unsigned int new)
{
    unsigned long flags;
    spin_lock_irqsave(&vt_event_lock, flags);
    struct vt_event_wait *wait;
    list_for_each_entry(wait, &vt_events, list) {
        if (wait->done || !(wait->event.event & event)) continue;
        wait->event = (struct vt_event){ .event = event, .oldev = old + 1, .newev = new + 1 };
        WRITE_ONCE(wait->done, true);
    }
    spin_unlock_irqrestore(&vt_event_lock, flags);
    wake_up_interruptible_all(&vt_event_waitqueue);
}

static int vt_event_wait_ioctl(struct vt_event __user *user)
{
    struct vt_event_wait waiter = {0};
    if (copy_from_user(&waiter.event, user, sizeof(*user))) return -EFAULT;
    if (waiter.event.event & ~VT_MAX_EVENT) return -EINVAL;
    unsigned long flags;
    spin_lock_irqsave(&vt_event_lock, flags);
    list_add_tail(&waiter.list, &vt_events);
    spin_unlock_irqrestore(&vt_event_lock, flags);
    int rc = wait_event_interruptible(vt_event_waitqueue, READ_ONCE(waiter.done));
    spin_lock_irqsave(&vt_event_lock, flags);
    list_del(&waiter.list);
    spin_unlock_irqrestore(&vt_event_lock, flags);
    if (rc && !waiter.done) return -EINTR;
    return copy_to_user(user, &waiter.event, sizeof(*user)) ? -EFAULT : 0;
}

int vt_waitactive(int n)
{
    return wait_event_interruptible(vt_event_waitqueue, READ_ONCE(fg_console) == n - 1) ? -EINTR : 0;
}

static bool vt_in_use(unsigned int index)
{
    struct vc_data *vc = vc_cons[index].d;
    return vc && kref_read(&vc->port.kref) > 1;
}

static int vt_disallocate(unsigned int index)
{
    if (vt_in_use(index) || (int)index == fg_console) return -EBUSY;
    if (index >= MIN_NR_CONSOLES) {
        struct vc_data *vc = vc_deallocate(index);
        if (vc) tty_port_put(&vc->port);
    }
    return 0;
}

static int vt_kdsetmode(struct vc_data *vc, unsigned long mode)
{
    if (mode == KD_TEXT0 || mode == KD_TEXT1) mode = KD_TEXT;
    if (mode != KD_TEXT && mode != KD_GRAPHICS) return -EINVAL;
    if (vc->vc_mode == mode) return 0;
    bool active = vc->vc_num == fg_console;
    if (active && console_vga_text_mode) {
        int rc = console_prepare_vt(mode == KD_GRAPHICS);
        if (rc) return rc;
    }
    vc->vc_mode = mode;
    if (active) {
        if (mode == KD_TEXT) vt_restore_console();
        console_vt_activate(vc->vc_num + 1, mode == KD_GRAPHICS);
        vt_event_post(mode == KD_TEXT ? VT_EVENT_UNBLANK : VT_EVENT_BLANK, fg_console, fg_console);
    }
    return 0;
}

static void reset_vc(struct vc_data *vc)
{
    vc->vt_mode = (struct vt_mode){ .mode = VT_AUTO };
    put_pid(vc->vt_pid);
    vc->vt_pid = NULL;
    vc->vt_newvt = -1;
    vt_reset_unicode(vc->vc_num);
    (void)vt_kdsetmode(vc, KD_TEXT);
}

void vt_pid_exit(unsigned int pid)
{
    for (unsigned int i = 0; i < MAX_NR_CONSOLES; ++i) {
        struct vc_data *vc = vc_cons[i].d;
        if (vc && vc->vt_mode.mode == VT_PROCESS && pid_nr(vc->vt_pid) == (int)pid)
            reset_vc(vc);
    }
}

static int vt_signal(struct vc_data *vc, int sig)
{
    struct task_struct *task = pid_task(vc->vt_pid, PIDTYPE_PID);
    if (!task || sig < 0 || (unsigned int)sig >= KERNEL_SIGNAL_ACTION_MAX) return -ESRCH;
    return sig ? sched_signal_user_process(sched_task_tgid(task), sig) : 0;
}

static void complete_change_console(struct vc_data *vc)
{
    if (vc->vc_num == fg_console) return;
    bool graphics = vc->vc_mode == KD_GRAPHICS;
    if (console_vga_text_mode && console_prepare_vt(graphics)) return;
    last_console = fg_console;
    if (vc_cons[fg_console].d->vc_mode == KD_GRAPHICS && !graphics)
        vt_restore_console();
    WRITE_ONCE(fg_console, vc->vc_num);
    vt_set_leds_compute_shiftstate();
    console_vt_activate(fg_console + 1, graphics);
    if (vc->vt_mode.mode == VT_PROCESS && vt_signal(vc, vc->vt_mode.acqsig))
        reset_vc(vc);
    vt_sysfs_notify();
    vt_event_post(VT_EVENT_SWITCH, last_console, fg_console);
}

void change_console(struct vc_data *new_vc)
{
    struct vc_data *old = vc_cons[fg_console].d;
    if (!new_vc || old == new_vc || vt_dont_switch) return;
    if (old->vt_mode.mode == VT_PROCESS) {
        old->vt_newvt = new_vc->vc_num;
        if (!vt_signal(old, old->vt_mode.relsig)) return;
        reset_vc(old);
    }
    if (old->vc_mode != KD_GRAPHICS) complete_change_console(new_vc);
}

static void console_callback(struct work_struct *work)
{
    (void)work;
    mutex_lock(&tty_mutex);
    int next = __atomic_exchange_n(&want_console, -1, __ATOMIC_ACQ_REL);
    if (vc_cons_allocated(next)) change_console(vc_cons[next].d);
    mutex_unlock(&tty_mutex);
}
static DECLARE_WORK(console_work, console_callback);

int set_console(int nr)
{
    struct vc_data *vc = vc_cons[fg_console].d;
    if (!vc_cons_allocated(nr) || vt_dont_switch || !vc ||
        (vc->vt_mode.mode == VT_AUTO && vc->vc_mode == KD_GRAPHICS)) return -EINVAL;
    WRITE_ONCE(want_console, nr);
    schedule_work(&console_work);
    return 0;
}

static int vt_reldisp(struct vc_data *vc, unsigned int release)
{
    if (vc->vt_mode.mode != VT_PROCESS) return -EINVAL;
    if (vc->vt_newvt < 0) return release == VT_ACKACQ ? 0 : -EINVAL;
    int newvt = vc->vt_newvt;
    vc->vt_newvt = -1;
    if (!release) return 0;
    int rc = vc_allocate(newvt);
    if (!rc) complete_change_console(vc_cons[newvt].d);
    return rc;
}

static void vt_setmode(struct vc_data *vc, const struct vt_mode *mode)
{
    vc->vt_mode = *mode;
    vc->vt_mode.frsig = 0;
    put_pid(vc->vt_pid);
    vc->vt_pid = get_pid(task_pid(sched_current_task()));
    vc->vt_newvt = -1;
}

static int vt_ioctl_locked(struct vc_data *vc, unsigned int cmd, unsigned long arg, bool perm)
{
    unsigned int index = vc->vc_num;
    void __user *up = (void __user *)arg;
    switch (cmd) {
    case VT_OPENQRY: {
        unsigned int i = 0;
        while (i < MAX_NR_CONSOLES && vt_in_use(i)) ++i;
        return put_user(i < MAX_NR_CONSOLES ? (int)i + 1 : -1, (int __user *)up);
    }
    case VT_GETSTATE: {
        struct vt_stat __user *stat = up;
        unsigned short state = 1;
        for (unsigned int i = 0; i < 15; ++i)
            if (vt_in_use(i)) state |= 2u << i;
        if (put_user(fg_console + 1, &stat->v_active)) return -EFAULT;
        return put_user(state, &stat->v_state);
    }
    case VT_GETMODE:
        return copy_to_user(up, &vc->vt_mode, sizeof(vc->vt_mode)) ? -EFAULT : 0;
    case VT_SETMODE: {
        if (!perm) return -EPERM;
        struct vt_mode mode;
        if (copy_from_user(&mode, up, sizeof(mode))) return -EFAULT;
        if (mode.mode != VT_AUTO && mode.mode != VT_PROCESS) return -EINVAL;
        vt_setmode(vc, &mode);
        return 0;
    }
    case VT_RELDISP:
        return perm ? vt_reldisp(vc, arg) : -EPERM;
    case VT_ACTIVATE: case VT_SETACTIVATE: {
        if (!perm) return -EPERM;
        struct vt_setactivate sa;
        if (cmd == VT_SETACTIVATE) {
            if (copy_from_user(&sa, up, sizeof(sa))) return -EFAULT;
            arg = sa.console;
        }
        if (!arg || arg > MAX_NR_CONSOLES) return -ENXIO;
        int rc = vc_allocate(arg - 1);
        if (rc) return rc;
        if (cmd == VT_SETACTIVATE) vt_setmode(vc_cons[arg - 1].d, &sa.mode);
        (void)set_console(arg - 1);
        return 0;
    }
    case VT_DISALLOCATE:
        if (arg > MAX_NR_CONSOLES) return -ENXIO;
        if (arg) return vt_disallocate(arg - 1);
        for (unsigned int i = MIN_NR_CONSOLES; i < MAX_NR_CONSOLES; ++i)
            (void)vt_disallocate(i);
        return 0;
    case VT_LOCKSWITCH: case VT_UNLOCKSWITCH:
        if (!capable(CAP_SYS_TTY_CONFIG)) return -EPERM;
        vt_dont_switch = cmd == VT_LOCKSWITCH;
        return 0;
    case VT_GETHIFONTMASK:
        return put_user(vc->vc_hi_font_mask, (unsigned short __user *)up);
    case KDGETMODE:
        return put_user(vc->vc_mode, (int __user *)up);
    case KDSETMODE:
        return perm ? vt_kdsetmode(vc, arg) : -EPERM;
    case KDGKBMODE:
        return put_user(vt_do_kdgkbmode(index), (int __user *)up);
    case KDSKBMODE:
        return perm ? vt_do_kdskbmode(index, arg) : -EPERM;
    case KDGKBMETA:
        return put_user(vt_do_kdgkbmeta(index), (int __user *)up);
    case KDSKBMETA:
        return vt_do_kdskbmeta(index, arg);
    case KDGKBLED: case KDSKBLED: case KDGETLED: case KDSETLED:
        return vt_do_kdskled(index, cmd, arg, perm);
    case KDGKBTYPE:
        return put_user(KB_101, (u8 __user *)up);
    default: return -ENOTTY;
    }
}

int vt_ioctl(struct tty_struct *tty, unsigned int cmd, unsigned long arg)
{
    struct task_struct *task = sched_current_task();
    if (!task || !task->signal || !tty->driver_data) return -ENOTTY;
    bool perm = task->signal->tty == tty || capable(CAP_SYS_TTY_CONFIG);
    if (cmd == VT_WAITACTIVE) {
        if (!perm) return -EPERM;
        if (!arg || arg > MAX_NR_CONSOLES) return -ENXIO;
        return vt_waitactive(arg);
    }
    if (cmd == VT_WAITEVENT) return vt_event_wait_ioctl((struct vt_event __user *)arg);
    mutex_lock(&tty_mutex);
    int rc = vt_ioctl_locked(tty->driver_data, cmd, arg, perm);
    mutex_unlock(&tty_mutex);
    return rc;
}
