/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_CONSOLE_H
#define _LINUX_CONSOLE_H
#include <linux/list.h>
#include <linux/bits.h>
#include <linux/types.h>

struct tty_driver;

enum cons_flags {
    CON_PRINTBUFFER = BIT(0), CON_CONSDEV = BIT(1), CON_ENABLED = BIT(2),
    CON_BOOT = BIT(3), CON_ANYTIME = BIT(4), CON_BRL = BIT(5), CON_EXTENDED = BIT(6),
    CON_SUSPENDED = BIT(7), CON_NBCON = BIT(8),
};

struct console {
    char name[16];
    void (*write)(struct console *, const char *, unsigned int);
    int (*read)(struct console *, char *, unsigned int);
    struct tty_driver *(*device)(struct console *, int *);
    void (*unblank)(void);
    int (*setup)(struct console *, char *);
    int (*exit)(struct console *);
    int (*match)(struct console *, char *, int, char *);
    short flags, index;
    int cflag;
    unsigned int ispeed, ospeed;
    u64 seq;
    unsigned long dropped;
    void *data;
    struct hlist_node node;
};

extern struct hlist_head console_list;
#define for_each_console(c) hlist_for_each_entry(c, &console_list, node)
static inline bool console_is_registered(const struct console *con)
{
    return !hlist_unhashed_lockless(&con->node);
}
enum con_flush_mode { CONSOLE_FLUSH_PENDING, CONSOLE_REPLAY_ALL };

void console_sysfs_notify(void);
void console_list_lock(void);
void console_list_unlock(void);
int add_preferred_console(char *name, int idx, char *options);
void console_setup_cmdline(const char *cmdline);
void register_console(struct console *con);
int unregister_console(struct console *con);
void console_start(struct console *con);
void console_stop(struct console *con);
struct tty_driver *console_device(int *index);
void console_flush_on_panic(enum con_flush_mode mode);
bool pr_flush(int timeout_ms, bool reset_on_progress);
extern int oops_in_progress;
void bust_spinlocks(int yes);
void printk_late_init(void);
void call_console_drivers(const char *text, size_t len, bool important);

#ifdef CONFIG_SERIAL_8250
int setup_earlycon(char *buf);
#else
static inline int setup_earlycon(char *buf) { (void)buf; return -1; }
#endif
#endif
