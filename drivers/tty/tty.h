/* SPDX-License-Identifier: Apache-2.0 */
#ifndef TTY_INTERNAL_H
#define TTY_INTERNAL_H
#include <linux/tty_flip.h>

extern struct mutex tty_mutex;
extern struct tty_driver *console_driver;
extern const struct file_operations tty_fops;
int tty_register_auxiliary(dev_t dev, const char *name, const struct file_operations *ops,
                           const struct attribute_group **groups, struct device **result);
int tty_alloc_file(struct file *file);
void tty_add_file(struct tty_struct *tty, struct file *file);
void tty_free_file(struct file *file);
void tty_clear_session(struct tty_struct *tty);
void tty_hangup_session(struct tty_struct *tty);
void tty_open_proc_set_tty(struct file *file, struct tty_struct *tty);
void vt_pid_exit(unsigned int pid);
extern int fg_console;
int tty_jobctrl_ioctl(struct tty_struct *tty, struct tty_struct *real_tty, struct file *file,
                      unsigned int cmd, unsigned long arg);
int __tty_check_change(struct tty_struct *tty, int sig);
int tty_release(struct inode *inode, struct file *file);
void pty_packet_event(struct tty_struct *tty, u8 set, u8 clear);
void tty_signal(struct tty_struct *tty, int sig);
int vt_ioctl(struct tty_struct *tty, unsigned int cmd, unsigned long arg);
int tty_do_resize(struct tty_struct *tty, struct winsize *ws);
void tty_buffer_flush_work(struct tty_port *port);
void tty_buffer_init(struct tty_port *port);
void tty_buffer_free_all(struct tty_port *port);
void tty_buffer_flush(struct tty_port *port);
int n_tty_open(struct tty_struct *tty);
void n_tty_set_termios(struct tty_struct *tty, const struct ktermios *old);
void n_tty_close(struct tty_struct *tty);
size_t n_tty_receive_buf2(struct tty_struct *tty, const u8 *cp, const u8 *fp, size_t count);
ssize_t n_tty_read(struct tty_struct *tty, struct file *file, struct iov_iter *to);
ssize_t n_tty_write(struct tty_struct *tty, struct file *file, struct iov_iter *from);
__poll_t n_tty_poll(struct tty_struct *tty, struct file *file, poll_table *wait);
void n_tty_flush_buffer(struct tty_struct *tty);
unsigned int n_tty_chars_in_buffer(struct tty_struct *tty);
long tty_mode_ioctl(struct tty_struct *tty, unsigned int cmd, unsigned long arg);
#endif
