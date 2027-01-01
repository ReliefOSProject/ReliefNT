/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_FCNTL_H
#define _LINUX_FCNTL_H
#include <uapi/linux/fcntl.h>
#ifdef __KERNEL__
#define O_RDONLY LINUX_O_RDONLY
#define O_WRONLY LINUX_O_WRONLY
#define O_RDWR LINUX_O_RDWR
#define O_ACCMODE LINUX_O_ACCMODE
#define O_CREAT LINUX_O_CREAT
#define O_EXCL LINUX_O_EXCL
#define O_NOCTTY LINUX_O_NOCTTY
#define O_TRUNC LINUX_O_TRUNC
#define O_APPEND LINUX_O_APPEND
#define O_NONBLOCK LINUX_O_NONBLOCK
#define O_DSYNC LINUX_O_DSYNC
#define O_ASYNC LINUX_O_ASYNC
#define O_DIRECT LINUX_O_DIRECT
#define O_LARGEFILE LINUX_O_LARGEFILE
#define O_DIRECTORY LINUX_O_DIRECTORY
#define O_NOFOLLOW LINUX_O_NOFOLLOW
#define O_NOATIME LINUX_O_NOATIME
#define O_CLOEXEC LINUX_O_CLOEXEC
#define O_SYNC LINUX_O_SYNC
#define O_PATH LINUX_O_PATH
#define AT_NO_AUTOMOUNT LINUX_AT_NO_AUTOMOUNT
#define AT_EMPTY_PATH LINUX_AT_EMPTY_PATH
#define AT_SYMLINK_NOFOLLOW LINUX_AT_SYMLINK_NOFOLLOW
#define O_TMPFILE LINUX_O_TMPFILE
#elif defined(__STDC_HOSTED__) && __STDC_HOSTED__
#include <fcntl.h>
/* Tests compile kernel paths with strict C flags, which hide GNU flags. */
#ifndef O_CLOEXEC
#define O_CLOEXEC LINUX_O_CLOEXEC
#endif
#ifndef O_PATH
#define O_PATH LINUX_O_PATH
#endif
#endif
#endif
