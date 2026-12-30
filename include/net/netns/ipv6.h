/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _NETNS_IPV6_H
#define _NETNS_IPV6_H

struct netns_ipv6 {
    struct ipv6_devconf *devconf_all;
    struct ipv6_devconf *devconf_dflt;
    struct net_ipv6_state *state;
};
#endif
