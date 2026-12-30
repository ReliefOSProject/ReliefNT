/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_TTY_H
#define _LINUX_TTY_H
#include <linux/tty_port.h>
#include <linux/poll.h>
#include <linux/uio.h>
#include <uapi/linux/tty.h>

#define TTY_THROTTLED 0
#define TTY_IO_ERROR 1
#define TTY_OTHER_CLOSED 2
#define TTY_EXCLUSIVE 3
#define NR_UNIX98_PTY_DEFAULT 4096
#define NR_UNIX98_PTY_RESERVE 1024
#define NR_UNIX98_PTY_MAX (1u << MINORBITS)
#define TTY_PTY_LOCK 16
#define TTY_HUPPED 18
#define TTY_NORMAL 0
#define TTY_BREAK 1
#define TTY_FRAME 2
#define TTY_PARITY 3
#define TTY_OVERRUN 4

struct tty_struct {
    struct kref kref;
    struct work_struct hangup_work;
    struct device *dev;
    struct tty_driver *driver;
    const struct tty_operations *ops;
    int index;
    struct mutex atomic_write_lock, legacy_mutex, winsize_mutex;
    struct ktermios termios, termios_locked;
    char name[64];
    unsigned long flags;
    int count;
    struct winsize winsize;
    struct {
        spinlock_t lock;
        bool stopped, tco_stopped;
    } flow;
    struct {
        spinlock_t lock;
        struct pid *session, *pgrp;
        unsigned char pktstatus;
        bool packet;
    } ctrl;
    bool hw_stopped;
    unsigned int receive_room;
    struct tty_struct *link;
    wait_queue_head_t write_wait, read_wait;
    void *disc_data, *driver_data;
    struct tty_port *port;
};

struct tty_file_private {
    struct tty_struct *tty;
    struct file *file;
    struct list_head list;
};

extern const struct class tty_class;
extern struct ktermios tty_std_termios;
static inline struct tty_struct *tty_kref_get(struct tty_struct *tty)
{
    if (tty) kref_get(&tty->kref);
    return tty;
}
static inline bool tty_io_error(struct tty_struct *tty) { return test_bit(TTY_IO_ERROR, &tty->flags); }
static inline bool tty_throttled(struct tty_struct *tty) { return test_bit(TTY_THROTTLED, &tty->flags); }
static inline const char *tty_name(const struct tty_struct *tty) { return tty->name; }
static inline dev_t tty_devnum(struct tty_struct *tty)
{
    return MKDEV(tty->driver->major, tty->driver->minor_start + tty->index);
}
void tty_kref_put(struct tty_struct *tty);
void tty_wakeup(struct tty_struct *tty);
void tty_hangup(struct tty_struct *tty);
void tty_vhangup(struct tty_struct *tty);
struct pid *tty_get_pgrp(struct tty_struct *tty);
struct tty_struct *get_current_tty(void);
int tty_check_change(struct tty_struct *tty);
struct tty_struct *alloc_tty_struct(struct tty_driver *driver, int index);
void tty_default_fops(struct file_operations *fops);
struct tty_struct *tty_init_dev(struct tty_driver *driver, int idx);
int tty_standard_install(struct tty_driver *driver, struct tty_struct *tty);
unsigned int tty_write_room(struct tty_struct *tty);
unsigned int tty_chars_in_buffer(struct tty_struct *tty);
void tty_driver_flush_buffer(struct tty_struct *tty);
void tty_wait_until_sent(struct tty_struct *tty, long timeout);
int tty_set_termios(struct tty_struct *tty, struct ktermios *new_termios);
speed_t tty_termios_baud_rate(const struct ktermios *termios);
speed_t tty_termios_input_baud_rate(const struct ktermios *termios);
void tty_termios_encode_baud_rate(struct ktermios *termios, speed_t input, speed_t output);
void tty_encode_baud_rate(struct tty_struct *tty, speed_t input, speed_t output);
static inline speed_t tty_get_baud_rate(struct tty_struct *tty)
{
    return tty_termios_baud_rate(&tty->termios);
}
#define I_IGNBRK(tty) ((tty)->termios.c_iflag & IGNBRK)
#define I_BRKINT(tty) ((tty)->termios.c_iflag & BRKINT)
#define I_IGNPAR(tty) ((tty)->termios.c_iflag & IGNPAR)
#define I_INPCK(tty) ((tty)->termios.c_iflag & INPCK)
#define I_IXON(tty) ((tty)->termios.c_iflag & IXON)
#define C_CLOCAL(tty) ((tty)->termios.c_cflag & CLOCAL)
#define C_HUPCL(tty) ((tty)->termios.c_cflag & HUPCL)
#define C_CRTSCTS(tty) ((tty)->termios.c_cflag & CRTSCTS)
#define L_ICANON(tty) ((tty)->termios.c_lflag & ICANON)
#define L_ECHO(tty) ((tty)->termios.c_lflag & ECHO)
#define START_CHAR(tty) ((tty)->termios.c_cc[VSTART])
#define STOP_CHAR(tty) ((tty)->termios.c_cc[VSTOP])
#endif
