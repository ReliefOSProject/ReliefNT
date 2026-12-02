/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_UAPI_LINUX_NEXTHOP_H
#define RELIEFNT_UAPI_LINUX_NEXTHOP_H
#include <linux/types.h>

struct nhmsg {
    uint8_t nh_family, nh_scope, nh_protocol, resvd;
    uint32_t nh_flags;
};

#define NHA_ID 1
#define NHA_GROUP 2
#define NHA_GROUP_TYPE 3
#define NHA_BLACKHOLE 4
#define NHA_OIF 5
#define NHA_GATEWAY 6
#define NHA_ENCAP_TYPE 7
#define NHA_ENCAP 8
#define NHA_GROUPS 9
#define NHA_MASTER 10
#define NHA_FDB 11

#endif
