/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_STAT_H
#define _LINUX_STAT_H
#include <linux/types.h>
#include <linux/kdev_t.h>
#include <linux/time64.h>
#include <linux/uidgid.h>
#if !defined(__KERNEL__) && defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <sys/stat.h>
#endif
#include <uapi/linux/stat.h>

struct kstat {
    u32 result_mask;
    umode_t mode;
    unsigned int nlink;
    u32 blksize;
    u64 attributes, attributes_mask, ino;
    dev_t dev, rdev;
    kuid_t uid;
    kgid_t gid;
    loff_t size;
    struct timespec64 atime, mtime, ctime, btime;
    u64 blocks, mnt_id;
    u32 dio_mem_align, dio_offset_align;
    u64 change_cookie, subvol;
    u32 atomic_write_unit_min, atomic_write_unit_max, atomic_write_segments_max;
};

#define STATX_CHANGE_COOKIE 0x40000000U
#ifdef __KERNEL__
#define S_IRWXUGO (S_IRWXU | S_IRWXG | S_IRWXO)
#define S_IRUGO (S_IRUSR | S_IRGRP | S_IROTH)
#define S_IWUGO (S_IWUSR | S_IWGRP | S_IWOTH)
#define S_IXUGO (S_IXUSR | S_IXGRP | S_IXOTH)
#endif
#endif
