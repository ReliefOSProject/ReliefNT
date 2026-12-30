/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_HIDRAW_H
#define __LINUX_HIDRAW_H
#include <linux/hid.h>
#include <linux/ioctl.h>
#include <uapi/linux/hidraw.h>
#ifdef CONFIG_HIDRAW
int hidraw_init(void);
void hidraw_exit(void);
int hidraw_report_event(struct hid_device *hid, u8 *data, int len);
int hidraw_connect(struct hid_device *hid);
void hidraw_disconnect(struct hid_device *hid);
#else
static inline int hidraw_init(void) { return 0; }
static inline void hidraw_exit(void) {}
static inline int hidraw_report_event(struct hid_device *hid, u8 *data, int len)
{
    (void)hid;
    (void)data;
    (void)len;
    return 0;
}
static inline int hidraw_connect(struct hid_device *hid) { (void)hid; return -ENODEV; }
static inline void hidraw_disconnect(struct hid_device *hid) { (void)hid; }
#endif
#endif
