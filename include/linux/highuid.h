/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_HIGHUID_H
#define _LINUX_HIGHUID_H
#include <linux/types.h>
#define DEFAULT_OVERFLOWUID 65534
#define DEFAULT_OVERFLOWGID 65534
extern int overflowuid, overflowgid;

#define high2lowuid(uid) ((uid) >> 16 ? (u16)overflowuid : (u16)(uid))
#define high2lowgid(gid) ((gid) >> 16 ? (u16)overflowgid : (u16)(gid))
#define low2highuid(uid) ((u16)(uid) == (u16)-1 ? (uid_t)-1 : (uid_t)(uid))
#define low2highgid(gid) ((u16)(gid) == (u16)-1 ? (gid_t)-1 : (gid_t)(gid))
#endif
