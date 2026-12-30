/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_IPV6_H
#define _LINUX_IPV6_H
#include <linux/atomic.h>
#include <linux/in6.h>

/** @brief IPv6 per-interface policy, also used for the all and default templates. */
struct ipv6_devconf {
    __s32 disable_ipv6, hop_limit, mtu6, forwarding, disable_policy, proxy_ndp;
    __s32 accept_ra, accept_redirects, autoconf, dad_transmits;
    __s32 rtr_solicits, rtr_solicit_interval, rtr_solicit_max_interval, rtr_solicit_delay;
    __s32 force_mld_version, mldv1_unsolicited_report_interval, mldv2_unsolicited_report_interval;
    __s32 use_tempaddr, temp_valid_lft, temp_prefered_lft;
    __s32 regen_min_advance, regen_max_retry, max_desync_factor, max_addresses, accept_ra_defrtr;
    __u32 ra_defrtr_metric;
    __s32 accept_ra_min_hop_limit, accept_ra_min_lft, accept_ra_pinfo, ignore_routes_with_linkdown;
    __s32 accept_ra_rtr_pref, rtr_probe_interval, accept_ra_rt_info_min_plen, accept_ra_rt_info_max_plen;
    __s32 accept_source_route, accept_ra_from_local, optimistic_dad, use_optimistic;
    atomic_t mc_forwarding;
    __s32 drop_unicast_in_l2_multicast, accept_dad, force_tllao, ndisc_notify, suppress_frag_ndisc;
    __s32 accept_ra_mtu, drop_unsolicited_na, accept_untracked_na;
    struct ipv6_stable_secret {
        bool initialized;
        struct in6_addr secret;
    } stable_secret;
    __s32 use_oif_addrs_only, keep_addr_on_down, seg6_enabled, seg6_require_hmac;
    __u32 enhanced_dad, addr_gen_mode;
    __s32 ndisc_tclass, rpl_seg_enabled;
    __u32 ioam6_id, ioam6_id_wide;
    __u8 ioam6_enabled, ndisc_evict_nocarrier, ra_honor_pio_life, ra_honor_pio_pflag;
    struct ctl_table_header *sysctl_header;
};
#endif
