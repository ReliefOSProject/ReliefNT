/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_UAPI_LINUX_NEIGHBOUR_H
#define RELIEFNT_UAPI_LINUX_NEIGHBOUR_H
#include <linux/types.h>

struct ndmsg {
    uint8_t ndm_family, ndm_pad1;
    uint16_t ndm_pad2;
    int32_t ndm_ifindex;
    uint16_t ndm_state;
    uint8_t ndm_flags, ndm_type;
};

#define NDA_DST 1
#define NDA_LLADDR 2
#define NTF_PROXY 0x08
#define NUD_INCOMPLETE 0x01
#define NUD_REACHABLE 0x02
#define NUD_STALE 0x04
#define NUD_DELAY 0x08
#define NUD_PROBE 0x10
#define NUD_FAILED 0x20
#define NUD_NOARP 0x40
#define NUD_PERMANENT 0x80

#endif
