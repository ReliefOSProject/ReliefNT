/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_TTY_DRIVER_H
#define _LINUX_TTY_DRIVER_H
#include <linux/cdev.h>
#include <linux/kref.h>
#include <linux/serial.h>
#include <linux/termios.h>

struct tty_struct;
struct tty_driver;
struct tty_port;
struct seq_file;

struct tty_operations {
    struct tty_struct *(*lookup)(struct tty_driver *, struct file *, int);
    int (*install)(struct tty_driver *, struct tty_struct *);
    void (*remove)(struct tty_driver *, struct tty_struct *);
    int (*open)(struct tty_struct *, struct file *);
    void (*close)(struct tty_struct *, struct file *);
    void (*shutdown)(struct tty_struct *);
    void (*cleanup)(struct tty_struct *);
    ssize_t (*write)(struct tty_struct *, const u8 *, size_t);
    int (*put_char)(struct tty_struct *, u8);
    void (*flush_chars)(struct tty_struct *);
    unsigned int (*write_room)(struct tty_struct *);
    unsigned int (*chars_in_buffer)(struct tty_struct *);
    int (*ioctl)(struct tty_struct *, unsigned int, unsigned long);
    long (*compat_ioctl)(struct tty_struct *, unsigned int, unsigned long);
    void (*set_termios)(struct tty_struct *, const struct ktermios *);
    void (*throttle)(struct tty_struct *);
    void (*unthrottle)(struct tty_struct *);
    void (*stop)(struct tty_struct *);
    void (*start)(struct tty_struct *);
    void (*hangup)(struct tty_struct *);
    int (*break_ctl)(struct tty_struct *, int);
    void (*flush_buffer)(struct tty_struct *);
    int (*ldisc_ok)(struct tty_struct *, int);
    void (*set_ldisc)(struct tty_struct *);
    void (*wait_until_sent)(struct tty_struct *, int);
    void (*send_xchar)(struct tty_struct *, char);
    int (*tiocmget)(struct tty_struct *);
    int (*tiocmset)(struct tty_struct *, unsigned int, unsigned int);
    int (*resize)(struct tty_struct *, struct winsize *);
    int (*get_icount)(struct tty_struct *, struct serial_icounter_struct *);
    int (*get_serial)(struct tty_struct *, struct serial_struct *);
    int (*set_serial)(struct tty_struct *, struct serial_struct *);
    void (*show_fdinfo)(struct tty_struct *, struct seq_file *);
    int (*proc_show)(struct seq_file *, void *);
};

struct tty_driver {
    struct kref kref;
    struct cdev **cdevs;
    struct module *owner;
    const char *driver_name, *name;
    int name_base, major, minor_start;
    unsigned int num;
    short type, subtype;
    struct ktermios init_termios;
    unsigned long flags;
    struct proc_dir_entry *proc_entry;
    struct tty_driver *other;
    struct tty_struct **ttys;
    struct tty_port **ports;
    struct ktermios **termios;
    void *driver_state;
    const struct tty_operations *ops;
    struct list_head tty_drivers;
};

#define TTY_DRIVER_INSTALLED 0x0001
#define TTY_DRIVER_RESET_TERMIOS 0x0002
#define TTY_DRIVER_REAL_RAW 0x0004
#define TTY_DRIVER_DYNAMIC_DEV 0x0008
#define TTY_DRIVER_DEVPTS_MEM 0x0010
#define TTY_DRIVER_HARDWARE_BREAK 0x0020
#define TTY_DRIVER_DYNAMIC_ALLOC 0x0040
#define TTY_DRIVER_UNNUMBERED_NODE 0x0080
#define TTY_DRIVER_TYPE_SYSTEM 1
#define TTY_DRIVER_TYPE_CONSOLE 2
#define TTY_DRIVER_TYPE_SERIAL 3
#define TTY_DRIVER_TYPE_PTY 4
#define TTY_DRIVER_TYPE_SCC 5
#define TTY_DRIVER_TYPE_SYSCONS 6
#define SERIAL_TYPE_NORMAL 1
#define PTY_TYPE_MASTER 1
#define PTY_TYPE_SLAVE 2

extern struct list_head tty_drivers;
struct tty_driver *__tty_alloc_driver(unsigned int lines, struct module *owner, unsigned long flags);
#define tty_alloc_driver(lines, flags) __tty_alloc_driver(lines, THIS_MODULE, flags)
static inline void tty_set_operations(struct tty_driver *driver, const struct tty_operations *ops)
{
    driver->ops = ops;
}
static inline struct tty_driver *tty_driver_kref_get(struct tty_driver *driver)
{
    kref_get(&driver->kref);
    return driver;
}
void tty_driver_kref_put(struct tty_driver *driver);
int tty_register_driver(struct tty_driver *driver);
void tty_unregister_driver(struct tty_driver *driver);
struct device *tty_register_device(struct tty_driver *driver, unsigned int index, struct device *parent);
struct device *tty_register_device_attr(struct tty_driver *driver, unsigned int index,
                        struct device *parent, void *drvdata, const struct attribute_group **groups);
void tty_unregister_device(struct tty_driver *driver, unsigned int index);
#endif
