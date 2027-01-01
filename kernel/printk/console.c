/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/console.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/jiffies.h>
#include <linux/sprintf.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <reliefnt/console.h>
#include <reliefnt/kmsg.h>

/* The boot console runs before workqueues are available. Once scheduling
 * starts, producers only stage complete records, even in interrupt context.
 * Never hold the producer lock while accessing console hardware. */
#define CONSOLE_RECORDS 64
#define CONSOLE_RESERVE 4
static struct console_record {
    unsigned int len;
    unsigned int targets;
    char data[PRINTK_CONSOLE_LINE_MAX];
} records[CONSOLE_RECORDS];
static u64 first_seq, next_seq;
static unsigned int dropped, serial_dropped;
static DEFINE_SPINLOCK(record_lock);
static DEFINE_SPINLOCK(console_lock);
HLIST_HEAD(console_list);
EXPORT_SYMBOL_GPL(console_list);

int oops_in_progress;
EXPORT_SYMBOL(oops_in_progress);
static bool deferred;

void bust_spinlocks(int yes)
{
    if (yes) ++oops_in_progress;
    else if (oops_in_progress) --oops_in_progress;
}

static DEFINE_MUTEX(console_mutex);
void console_list_lock(void)
{
    mutex_lock(&console_mutex);
}
EXPORT_SYMBOL(console_list_lock);

void console_list_unlock(void)
{
    mutex_unlock(&console_mutex);
}
EXPORT_SYMBOL(console_list_unlock);

static struct {
    char name[16], options[64];
    int index;
} console_cmdline[8];
static unsigned int nr_consoles;
static int preferred_console = -1;

int add_preferred_console(char *name, int idx, char *options)
{
    if (!name || !*name || strlen(name) >= sizeof(console_cmdline[0].name)) return -EINVAL;
    unsigned int i;
    for (i = 0; i < nr_consoles; ++i)
        if (!strcmp(name, console_cmdline[i].name) && idx == console_cmdline[i].index) break;
    if (i >= sizeof(console_cmdline) / sizeof(console_cmdline[0])) return -E2BIG;
    if (i == nr_consoles) ++nr_consoles;
    memcpy(console_cmdline[i].name, name, strlen(name) + 1);
    console_cmdline[i].index = idx;
    size_t n = options ? strlen(options) : 0;
    if (n >= sizeof(console_cmdline[i].options)) n = sizeof(console_cmdline[i].options) - 1;
    if (n) memcpy(console_cmdline[i].options, options, n);
    console_cmdline[i].options[n] = 0;
    preferred_console = i;
    return 0;
}

/**
 * @brief Record console= preferences before registering runtime consoles.
 * @param cmdline Optional NUL-terminated boot arguments.
 */
void console_setup_cmdline(const char *cmdline)
{
    const char *p = cmdline;
    while (p && *p) {
        while (*p == ' ' || *p == '\t') ++p;
        const char *arg = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        if (p - arg == 2 && !memcmp(arg, "--", 2)) break;
        if (p - arg <= 8 || memcmp(arg, "console=", 8)) continue;
        const char *s = arg + 8;
        /* Both screen backends use the active VT as their console device. */
        if ((p - s == 3 && !memcmp(s, "vga", 3)) ||
            (p - s == 11 && !memcmp(s, "framebuffer", 11))) {
            add_preferred_console("tty", 0, NULL);
            continue;
        }
        char name[16] = {0}, opts[64] = {0};
        size_t n = 0;
        while (s < p && (*s < '0' || *s > '9') && *s != ',' && n < sizeof(name) - 1)
            name[n++] = *s++;
        int index = 0;
        while (s < p && *s >= '0' && *s <= '9' && index < 32768) index = index * 10 + *s++ - '0';
        if (index > 32767 || (s < p && *s != ',')) continue;
        if (s < p && (size_t)(p - s - 1) < sizeof(opts)) memcpy(opts, s + 1, p - s - 1);
        add_preferred_console(name, index, opts);
    }
}

/**
 * @brief Classify the VT separately from serial console drivers.
 * @param con Console being classified. @return True for a VT driver.
 */
static bool console_is_vt(const struct console *con)
{
    return !strcmp(con->name, "tty");
}

/**
 * @brief Register the preferred console or an additional selected output sink.
 * @param con Persistent console driver descriptor.
 */
void register_console(struct console *con)
{
    if (!con || !con->write || console_is_registered(con)) return;
    char *options = NULL;
    bool preferred = !nr_consoles && console_is_vt(con);
    if (!(con->flags & CON_BOOT) && nr_consoles) {
        unsigned int i;
        for (i = 0; i < nr_consoles; ++i)
            if (!strcmp(console_cmdline[i].name, con->name) &&
                (con->index < 0 || con->index == console_cmdline[i].index)) break;
        if (i < nr_consoles) {
            con->index = console_cmdline[i].index;
            preferred = (int)i == preferred_console;
            if (console_cmdline[i].options[0]) options = console_cmdline[i].options;
        } else if (strcmp(con->name, "ttyS") || con->index > 0 ||
                   !console_log_serial_selected()) {
            return;
        }
    }
    if (con->index < 0) con->index = 0;
    if (con->setup && con->setup(con, options)) return;
    unsigned long flags;
    console_list_lock();
    spin_lock_irqsave(&console_lock, flags);
    if (console_is_registered(con)) goto out;
    struct console *cur;
    struct hlist_node *next;
    hlist_for_each_entry_safe(cur, next, &console_list, node) {
        bool same_output = console_is_vt(cur) == console_is_vt(con);
        if (con->flags & CON_BOOT) {
            if (same_output && !(cur->flags & CON_BOOT)) goto out;
        } else if ((cur->flags & CON_BOOT) &&
                   (same_output || !console_log_serial_selected())) {
            hlist_del_init(&cur->node);
            cur->flags &= ~(CON_ENABLED | CON_CONSDEV);
        }
    }
    if (preferred && console_list.first)
        hlist_entry(console_list.first, struct console, node)->flags &= ~CON_CONSDEV;
    if (preferred || !console_list.first ||
        !(hlist_entry(console_list.first, struct console, node)->flags & CON_CONSDEV))
        con->flags |= CON_CONSDEV;
    con->flags |= CON_ENABLED;
    con->seq = first_seq;
    if (con->flags & CON_CONSDEV) hlist_add_head(&con->node, &console_list);
    else hlist_add_behind(&con->node, console_list.first);
out:
    spin_unlock_irqrestore(&console_lock, flags);
    console_list_unlock();
    console_sysfs_notify();
}
EXPORT_SYMBOL(register_console);

int unregister_console(struct console *con)
{
    unsigned long flags;
    console_list_lock();
    spin_lock_irqsave(&console_lock, flags);
    if (!console_is_registered(con)) {
        spin_unlock_irqrestore(&console_lock, flags);
        console_list_unlock();
        return -ENODEV;
    }
    hlist_del_init(&con->node);
    if ((con->flags & CON_CONSDEV) && console_list.first)
        hlist_entry(console_list.first, struct console, node)->flags |= CON_CONSDEV;
    con->flags &= ~(CON_ENABLED | CON_CONSDEV);
    spin_unlock_irqrestore(&console_lock, flags);
    console_list_unlock();
    console_sysfs_notify();
    return con->exit ? con->exit(con) : 0;
}
EXPORT_SYMBOL(unregister_console);

void console_start(struct console *con)
{
    unsigned long flags;
    spin_lock_irqsave(&console_lock, flags);
    con->flags |= CON_ENABLED;
    spin_unlock_irqrestore(&console_lock, flags);
}
EXPORT_SYMBOL(console_start);

void console_stop(struct console *con)
{
    unsigned long flags;
    spin_lock_irqsave(&console_lock, flags);
    con->flags &= ~CON_ENABLED;
    spin_unlock_irqrestore(&console_lock, flags);
}
EXPORT_SYMBOL(console_stop);

struct tty_driver *console_device(int *index)
{
    unsigned long flags;
    struct console *con;
    struct tty_driver *drv = NULL;
    spin_lock_irqsave(&console_lock, flags);
    for_each_console(con) {
        if (con->device && (drv = con->device(con, index))) break;
    }
    spin_unlock_irqrestore(&console_lock, flags);
    return drv;
}
EXPORT_SYMBOL(console_device);

/**
 * @brief Deliver a record to its selected sinks under the console lock.
 * @param text Resident source bytes. @param len Byte count.
 * @param lost Pending records dropped before this write.
 * @param targets Bitmask of the selected printk_console_target values.
 */
static void console_emit(const char *text, unsigned int len, unsigned int lost,
                         unsigned int targets)
{
    struct console *con;
    bool vt_present = false;
    for_each_console(con) {
        bool vt = console_is_vt(con);
        if (vt) vt_present = true;
        unsigned int target = vt ? PRINTK_CONSOLE_VT : PRINTK_CONSOLE_SERIAL;
        if (!(targets & target) || !(con->flags & CON_ENABLED) ||
            (con->flags & CON_SUSPENDED)) continue;
        con->dropped += lost;
        con->write(con, text, len);
        ++con->seq;
    }
    if ((targets & PRINTK_CONSOLE_VT) && !vt_present)
        console_emit_display(text, len);
}

static bool console_flush_one(void)
{
    struct console_record record;
    unsigned long flags;
    spin_lock_irqsave(&console_lock, flags);
    spin_lock(&record_lock);
    if (first_seq == next_seq) {
        spin_unlock(&record_lock);
        spin_unlock_irqrestore(&console_lock, flags);
        return false;
    }
    record = records[first_seq++ % CONSOLE_RECORDS];
    unsigned int lost = dropped;
    unsigned int serial_lost = serial_dropped;
    dropped = 0;
    serial_dropped = 0;
    spin_unlock(&record_lock);
    if (serial_lost) {
        char message[72];
        int count = snprintf(message, sizeof(message),
                             "[printk] console queue full, dropped %u records\n", serial_lost);
        console_emit(message, (unsigned int)count, 0, PRINTK_CONSOLE_SERIAL);
    }
    console_emit(record.data, record.len, lost, record.targets);
    spin_unlock_irqrestore(&console_lock, flags);
    return true;
}

static void console_work_fn(struct work_struct *work)
{
    (void)work;
    while (console_flush_one()) { }
}
static DECLARE_WORK(console_work, console_work_fn);

void printk_late_init(void)
{
    __atomic_store_n(&deferred, true, __ATOMIC_RELEASE);
}

/** @copydoc printk_console_write_emergency */
void printk_console_write_emergency(const char *text, size_t length)
{
#ifdef CONFIG_SERIAL_8250
    /* The initialization-time COM1 writer stays usable after unregistering the
     * boot console and does not acquire the runtime port or console locks. */
    extern struct console early_serial8250_console;
    struct console *con = &early_serial8250_console;
    if (con->write) con->write(con, text, length);
#else
    (void)text;
    (void)length;
#endif
}

/** @copydoc printk_console_write */
void printk_console_write(const char *text, size_t length, bool important,
                           unsigned int targets)
{
    if (!text || !length || !targets) return;
    if (oops_in_progress) {
        if (targets & PRINTK_CONSOLE_SERIAL)
            printk_console_write_emergency(text, length);
        return;
    }
    unsigned long flags;
    spin_lock_irqsave(&record_lock, flags);
    if (length > sizeof(records[0].data) ||
        next_seq - first_seq >= CONSOLE_RECORDS - (important ? 0 : CONSOLE_RESERVE)) {
        if (dropped != ~0u) ++dropped;
        if ((targets & PRINTK_CONSOLE_SERIAL) && serial_dropped != ~0u) ++serial_dropped;
        spin_unlock_irqrestore(&record_lock, flags);
        return;
    }
    struct console_record *record = &records[next_seq % CONSOLE_RECORDS];
    record->len = length;
    record->targets = targets;
    memcpy(record->data, text, length);
    __atomic_store_n(&next_seq, next_seq + 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&record_lock, flags);
    if (__atomic_load_n(&deferred, __ATOMIC_ACQUIRE)) schedule_work(&console_work);
    else console_work_fn(NULL);
}

/**
 * @brief Deliver internal console text to all output sinks.
 * @param text Resident source bytes. @param len Byte count.
 * @param important Whether the record may use reserved queue capacity.
 */
void call_console_drivers(const char *text, size_t len, bool important)
{
    printk_console_write(text, len, important, PRINTK_CONSOLE_VT | PRINTK_CONSOLE_SERIAL);
}

bool pr_flush(int timeout_ms, bool reset_on_progress)
{
    unsigned long timeout = msecs_to_jiffies(timeout_ms);
    unsigned long end = jiffies + timeout;
    while (console_flush_one()) {
        if (reset_on_progress) end = jiffies + timeout;
        if (timeout_ms >= 0 && time_after_eq(jiffies, end)) break;
    }
    return first_seq == next_seq;
}
EXPORT_SYMBOL(pr_flush);

/**
 * @brief Drain committed serial records without acquiring locks during panic.
 * @param mode Select pending records or replay the retained queue.
 */
void console_flush_on_panic(enum con_flush_mode mode)
{
    /* A stopped CPU may own either lock. Read only already committed
     * records and bypass normal scheduling and UART locking. */
    u64 end = __atomic_load_n(&next_seq, __ATOMIC_ACQUIRE);
    if (mode == CONSOLE_REPLAY_ALL)
        first_seq = end > CONSOLE_RECORDS ? end - CONSOLE_RECORDS : 0;
    while (first_seq < end) {
        struct console_record *record = &records[first_seq++ % CONSOLE_RECORDS];
        if (record->targets & PRINTK_CONSOLE_SERIAL)
            printk_console_write_emergency(record->data, record->len);
    }
}
