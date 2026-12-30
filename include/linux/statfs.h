/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_STATFS_H
#define _LINUX_STATFS_H
#include <linux/types.h>
#ifdef __KERNEL__
#include <asm/statfs.h>
#endif

struct kstatfs {
    long f_type, f_bsize;
    u64 f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    __kernel_fsid_t f_fsid;
    long f_namelen, f_frsize, f_flags, f_spare[4];
};

#define ST_RDONLY 1
#define ST_NOSUID 2
#define ST_NODEV 4
#define ST_NOEXEC 8
#define ST_SYNCHRONOUS 16
#define ST_VALID 32
#define ST_MANDLOCK 64
#define ST_NOATIME 1024
#define ST_NODIRATIME 2048
#define ST_RELATIME 4096
#define ST_NOSYMFOLLOW 8192
#endif
