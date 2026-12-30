/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _UAPI_LINUX_MOUNT_H
#define _UAPI_LINUX_MOUNT_H
#include <linux/types.h>

#define MS_RDONLY       1UL
#define MS_NOSUID       2UL
#define MS_NODEV        4UL
#define MS_NOEXEC       8UL
#define MS_SYNCHRONOUS  16UL
#define MS_REMOUNT      32UL
#define MS_MANDLOCK     64UL
#define MS_DIRSYNC      128UL
#define MS_NOSYMFOLLOW  256UL
#define MS_NOATIME      1024UL
#define MS_NODIRATIME   2048UL
#define MS_BIND         4096UL
#define MS_MOVE         8192UL
#define MS_REC          16384UL
#define MS_SILENT       32768UL
#define MS_POSIXACL     (1UL << 16)
#define MS_UNBINDABLE   (1UL << 17)
#define MS_PRIVATE      (1UL << 18)
#define MS_SLAVE        (1UL << 19)
#define MS_SHARED       (1UL << 20)
#define MS_RELATIME     (1UL << 21)
#define MS_KERNMOUNT    (1UL << 22)
#define MS_I_VERSION    (1UL << 23)
#define MS_STRICTATIME  (1UL << 24)
#define MS_LAZYTIME     (1UL << 25)
#define MS_SUBMOUNT     (1UL << 26)
#define MS_NOREMOTELOCK (1UL << 27)
#define MS_NOSEC        (1UL << 28)
#define MS_BORN         (1UL << 29)
#define MS_ACTIVE       (1UL << 30)
#define MS_NOUSER       (1UL << 31)
#define MS_RMT_MASK     (MS_RDONLY | MS_SYNCHRONOUS | MS_MANDLOCK | MS_I_VERSION | MS_LAZYTIME)
/* Legacy mount(2) magic carries no policy and is discarded when present. */
#define MS_MGC_VAL      0xc0ed0000UL
#define MS_MGC_MSK      0xffff0000UL

#define OPEN_TREE_CLONE          1
#define OPEN_TREE_CLOEXEC        O_CLOEXEC
#define FSOPEN_CLOEXEC           1
#define FSMOUNT_CLOEXEC          1
#define FSPICK_CLOEXEC           1
#define FSPICK_SYMLINK_NOFOLLOW  2
#define FSPICK_NO_AUTOMOUNT      4
#define FSPICK_EMPTY_PATH        8

enum fsconfig_command {
    FSCONFIG_SET_FLAG, FSCONFIG_SET_STRING, FSCONFIG_SET_BINARY,
    FSCONFIG_SET_PATH, FSCONFIG_SET_PATH_EMPTY, FSCONFIG_SET_FD,
    FSCONFIG_CMD_CREATE, FSCONFIG_CMD_RECONFIGURE, FSCONFIG_CMD_CREATE_EXCL,
};

#define MOVE_MOUNT_F_SYMLINKS    0x00000001
#define MOVE_MOUNT_F_AUTOMOUNTS  0x00000002
#define MOVE_MOUNT_F_EMPTY_PATH  0x00000004
#define MOVE_MOUNT_T_SYMLINKS    0x00000010
#define MOVE_MOUNT_T_AUTOMOUNTS  0x00000020
#define MOVE_MOUNT_T_EMPTY_PATH  0x00000040
#define MOVE_MOUNT_SET_GROUP     0x00000100
#define MOVE_MOUNT__MASK         0x00000377
#define MOVE_MOUNT_BENEATH       0x00000200

#define MOUNT_ATTR_RDONLY        0x00000001
#define MOUNT_ATTR_NOSUID        0x00000002
#define MOUNT_ATTR_NODEV         0x00000004
#define MOUNT_ATTR_NOEXEC        0x00000008
#define MOUNT_ATTR__ATIME        0x00000070
#define MOUNT_ATTR_RELATIME      0x00000000
#define MOUNT_ATTR_IDMAP         0x00100000
#define MOUNT_ATTR_NOATIME       0x00000010
#define MOUNT_ATTR_STRICTATIME   0x00000020
#define MOUNT_ATTR_NODIRATIME    0x00000080
#define MOUNT_ATTR_NOSYMFOLLOW   0x00200000

struct mount_attr {
    __u64 attr_set, attr_clr, propagation, userns_fd;
};
#define MOUNT_ATTR_SIZE_VER0 32

struct mnt_id_req {
    __u32 size, spare;
    __u64 mnt_id, param, mnt_ns_id;
};
#define MNT_ID_REQ_SIZE_VER0 24
#define MNT_ID_REQ_SIZE_VER1 32

struct statmount {
    __u32 size, mnt_opts;
    __u64 mask;
    __u32 sb_dev_major, sb_dev_minor;
    __u64 sb_magic;
    __u32 sb_flags, fs_type;
    __u64 mnt_id, mnt_parent_id;
    __u32 mnt_id_old, mnt_parent_id_old;
    __u64 mnt_attr, mnt_propagation, mnt_peer_group, mnt_master, propagate_from;
    __u32 mnt_root, mnt_point;
    __u64 mnt_ns_id, __spare2[49];
    char str[];
};
#define STATMOUNT_SB_BASIC       (1U << 0)
#define STATMOUNT_MNT_BASIC      (1U << 1)
#define STATMOUNT_PROPAGATE_FROM (1U << 2)
#define STATMOUNT_MNT_ROOT       (1U << 3)
#define STATMOUNT_MNT_POINT      (1U << 4)
#define STATMOUNT_FS_TYPE        (1U << 5)
#define STATMOUNT_MNT_NS_ID      (1U << 6)
#define STATMOUNT_MNT_OPTS       (1U << 7)
#define LSMT_ROOT                (~0ULL)
#define LISTMOUNT_REVERSE        1U

#endif
