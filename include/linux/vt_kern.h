/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_VT_KERN_H
#define _LINUX_VT_KERN_H
#include <linux/console_struct.h>

extern struct tty_driver *console_driver;
int vc_allocate(unsigned int console);
int vc_cons_allocated(unsigned int console);
struct vc_data *vc_deallocate(unsigned int console);
int set_console(int nr);
int vt_waitactive(int n);
void change_console(struct vc_data *vc);
void vt_reset_unicode(unsigned int console);
void vt_event_post(unsigned int event, unsigned int old, unsigned int new);
extern bool vt_dont_switch;
int vt_do_kdskbmode(unsigned int console, unsigned int arg);
int vt_do_kdgkbmode(unsigned int console);
int vt_do_kdskbmeta(unsigned int console, unsigned int arg);
int vt_do_kdgkbmeta(unsigned int console);
int vt_do_kdskled(unsigned int console, int cmd, unsigned long arg, int perm);
unsigned int vt_enter_sequence(void);
void vt_sysfs_notify(void);
void respond_string(u32 number, const char *bytes, size_t len);
#endif
