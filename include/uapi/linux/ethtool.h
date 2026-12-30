/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_UAPI_LINUX_ETHTOOL_H
#define RELIEFNT_UAPI_LINUX_ETHTOOL_H

#include <linux/types.h>

/* Read-only SIOCETHTOOL operations, Linux 6.12 wire layout. */
#define ETHTOOL_GDRVINFO  0x00000003
#define ETHTOOL_GLINK     0x0000000a
#define ETHTOOL_GPERMADDR 0x00000020
#define ETHTOOL_FWVERS_LEN 32
#define ETHTOOL_BUSINFO_LEN 32
#define ETHTOOL_EROMVERS_LEN 32
struct ethtool_drvinfo {
    __u32 cmd;
    char driver[32], version[32];
    char fw_version[ETHTOOL_FWVERS_LEN], bus_info[ETHTOOL_BUSINFO_LEN];
    char erom_version[ETHTOOL_EROMVERS_LEN], reserved2[12];
    __u32 n_priv_flags, n_stats, testinfo_len, eedump_len, regdump_len;
};
struct ethtool_value { __u32 cmd, data; };
struct ethtool_perm_addr {
    __u32 cmd, size;
    __u8 data[];
};
#endif
