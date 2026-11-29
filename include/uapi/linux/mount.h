#ifndef RELIEFOS_UAPI_LINUX_MOUNT_H
#define RELIEFOS_UAPI_LINUX_MOUNT_H

/* Linux mount(2) flags supported by the ReliefOS VFS. */
#define MS_RDONLY       1UL
#define MS_NOSUID       2UL
#define MS_NODEV        4UL
#define MS_NOEXEC       8UL
#define MS_SYNCHRONOUS  16UL
#define MS_REMOUNT      32UL
#define MS_MANDLOCK     64UL
#define MS_DIRSYNC      128UL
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
/* Legacy mount(2) magic carries no policy and is discarded when present. */
#define MS_MGC_VAL      0xc0ed0000UL
#define MS_MGC_MSK      0xffff0000UL

#define MNT_FORCE       1
#define MNT_DETACH      2
#define MNT_EXPIRE      4
#define UMOUNT_NOFOLLOW 8

#define FSOPEN_CLOEXEC           0x00000001
#define FSMOUNT_CLOEXEC          0x00000001
#define FSCONFIG_SET_FLAG        0
#define FSCONFIG_SET_STRING      1
#define FSCONFIG_CMD_CREATE      6
#define FSCONFIG_CMD_RECONFIGURE 7

#define MOVE_MOUNT_F_SYMLINKS    0x00000001
#define MOVE_MOUNT_F_AUTOMOUNTS  0x00000002
#define MOVE_MOUNT_F_EMPTY_PATH  0x00000004
#define MOVE_MOUNT_T_SYMLINKS    0x00000010
#define MOVE_MOUNT_T_AUTOMOUNTS  0x00000020
#define MOVE_MOUNT_T_EMPTY_PATH  0x00000040
#define MOVE_MOUNT_BENEATH       0x00000200

#define MOUNT_ATTR_RDONLY        0x00000001
#define MOUNT_ATTR_NOSUID        0x00000002
#define MOUNT_ATTR_NODEV         0x00000004
#define MOUNT_ATTR_NOEXEC        0x00000008
#define MOUNT_ATTR__ATIME        0x00000070
#define MOUNT_ATTR_NOATIME       0x00000010
#define MOUNT_ATTR_STRICTATIME   0x00000020
#define MOUNT_ATTR_NODIRATIME    0x00000080
#define MOUNT_ATTR_NOSYMFOLLOW   0x00200000

#endif
