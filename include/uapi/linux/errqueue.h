/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_UAPI_LINUX_ERRQUEUE_H
#define RELIEFNT_UAPI_LINUX_ERRQUEUE_H

#include <linux/types.h>

/* Linux extended socket error ABI. The offender sockaddr immediately follows. */
struct sock_extended_err {
    __u32 ee_errno;
    __u8 ee_origin, ee_type, ee_code, ee_pad;
    __u32 ee_info, ee_data;
};

#define SO_EE_ORIGIN_NONE 0
#define SO_EE_ORIGIN_LOCAL 1
#define SO_EE_ORIGIN_ICMP 2
#define SO_EE_ORIGIN_ICMP6 3
#define SO_EE_OFFENDER(error) ((struct sockaddr *)((error) + 1))

_Static_assert(sizeof(struct sock_extended_err) == 16, "Linux extended error size");

#endif
