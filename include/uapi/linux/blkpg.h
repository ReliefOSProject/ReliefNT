/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _UAPI_LINUX_BLKPG_H
#define _UAPI_LINUX_BLKPG_H

#include <linux/ioctl.h>

#define BLKPG _IO(0x12, 105)
#define BLKPG_ADD_PARTITION    1
#define BLKPG_DEL_PARTITION    2
#define BLKPG_RESIZE_PARTITION 3
#define BLKPG_DEVNAMELTH 64
#define BLKPG_VOLNAMELTH 64

struct blkpg_ioctl_arg {
    int op, flags, datalen;
    void *data;
};

/* Both ranges are byte counts. The two legacy name fields are ignored. */
struct blkpg_partition {
    long long start, length;
    int pno;
    char devname[BLKPG_DEVNAMELTH];
    char volname[BLKPG_VOLNAMELTH];
};

#endif
