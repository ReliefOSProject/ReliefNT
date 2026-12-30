#ifndef RELIEFOS_UAPI_LINUX_FS_H
#define RELIEFOS_UAPI_LINUX_FS_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define NR_FILE 8192
struct files_stat_struct {
    unsigned long nr_files;
    unsigned long nr_free_files;
    unsigned long max_files;
};

#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define SEEK_DATA 3
#define SEEK_HOLE 4
#endif
#define SEEK_MAX SEEK_HOLE

/* Linux 6.12 per-operation preadv2/pwritev2 flags. */
typedef int __kernel_rwf_t;
#ifndef RWF_HIPRI
#define RWF_HIPRI    0x00000001u
#endif
#define RWF_DSYNC    0x00000002u
#define RWF_SYNC     0x00000004u
#define RWF_NOWAIT   0x00000008u
#define RWF_APPEND   0x00000010u
#define RWF_NOAPPEND 0x00000020u
#define RWF_ATOMIC   0x00000040u
#define RWF_SUPPORTED (RWF_HIPRI | RWF_DSYNC | RWF_SYNC | RWF_NOWAIT | RWF_APPEND | RWF_NOAPPEND | RWF_ATOMIC)

#define RENAME_NOREPLACE (1 << 0)
#define RENAME_EXCHANGE  (1 << 1)
#define RENAME_WHITEOUT  (1 << 2)

/* Linux block-device ioctls supported by the ReliefOS block layer. */
#define BLKROSET      _IO(0x12, 93)
#define BLKROGET      _IO(0x12, 94)
#define BLKRRPART     _IO(0x12, 95)
#define BLKGETSIZE    _IO(0x12, 96)
#define BLKFLSBUF     _IO(0x12, 97)
#define BLKSECTGET    _IO(0x12, 103)
#define BLKSSZGET     _IO(0x12, 104)
#define BLKBSZGET     _IOR(0x12, 112, __u64)
#define BLKBSZSET     _IOW(0x12, 113, __u64)
#define BLKGETSIZE64  _IOR(0x12, 114, __u64)
#define BLKIOMIN      _IO(0x12, 120)
#define BLKIOOPT      _IO(0x12, 121)
#define BLKALIGNOFF   _IO(0x12, 122)
#define BLKPBSZGET    _IO(0x12, 123)
#define BLKDISCARDZEROES _IO(0x12, 124)
#define BLKROTATIONAL _IO(0x12, 126)
#define BLKGETDISKSEQ _IOR(0x12, 128, __u64)

#endif
