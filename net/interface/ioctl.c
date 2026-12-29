/* SPDX-License-Identifier: Apache-2.0 */
#include "../internal.h"
#include <reliefnt/socket_usercopy.h>
#include <linux/ipv6_route.h>
#include <linux/rtnetlink.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/netlink.h>
#include <reliefnt/user_namespace.h>
#include <reliefnt/version.h>
#include <linux/ethtool.h>

/** @brief Export whole IPv4 ifreq records for a network's configured interfaces.
 * @param ns Borrowed network, NULL for the initial network.
 * @param task Calling task for user-memory validation.
 * @param address User pointer to the native ifconf record.
 * @return Zero, negative errno or a user-memory prerequisite wait marker.
 */
static int interface_conf(struct net_namespace *ns, struct task *task, uint64_t address)
{
    struct ifconf conf;
    int rc = socket_user_import(task, address, &conf, sizeof(conf));
    if (rc) return rc;
    rc = socket_user_prepare(task, address, sizeof(conf), true);
    if (rc) return rc;
    if (!user_range_writable(address, sizeof(conf))) return -LINUX_EFAULT;
    if (conf.ifc_len < 0) return -LINUX_EINVAL;
    uint32_t count = 0;
    for (uint32_t index = net_interface_next(ns, 0); index; index = net_interface_next(ns, index)) {
        struct reliefos_net_config config;
        if (!net_interface_get_config(ns, index, &config) && config.local_ip) ++count;
    }
    uint32_t available = count * sizeof(struct ifreq);
    if (!conf.ifc_buf) conf.ifc_len = (int32_t)available;
    else {
        uint32_t room = (uint32_t)conf.ifc_len / sizeof(struct ifreq);
        if (room > count) room = count;
        uint32_t bytes = room * sizeof(struct ifreq);
        if (bytes) {
            rc = socket_user_prepare(task, (uintptr_t)conf.ifc_buf, bytes, true);
            if (rc) return rc;
            if (!user_range_writable((uintptr_t)conf.ifc_buf, bytes)) return -LINUX_EFAULT;
            uint32_t written = 0;
            for (uint32_t index = net_interface_next(ns, 0); index && written < room;
                 index = net_interface_next(ns, index)) {
                struct reliefos_net_config config;
                if (net_interface_get_config(ns, index, &config) || !config.local_ip) continue;
                struct ifreq result = {0};
                (void)net_interface_name(ns, index, result.ifr_name);
                result.ifr_addr.sa_family = AF_INET;
                net_put_u32((uint8_t *)&result.ifr_addr + 4, config.local_ip);
                net_memcpy((void *)((uintptr_t)conf.ifc_buf + written * sizeof(result)),
                           &result, sizeof(result));
                ++written;
            }
        }
        conf.ifc_len = (int32_t)bytes;
    }
    net_memcpy((void *)(uintptr_t)address, &conf, sizeof(conf));
    return 0;
}

/** @brief Select the best connected NIC for a legacy gateway-only request.
 * @param ns Borrowed network, NULL for the initial network.
 * @param gateway Host-order gateway address.
 * @return Matching interface index, or zero when no connected NIC matches.
 */
static uint32_t interface_for_gateway(struct net_namespace *ns, uint32_t gateway)
{
    uint32_t selected = 0, best_mask = 0;
    for (uint32_t index = net_interface_next(ns, NET_IF_LOOPBACK); index;
         index = net_interface_next(ns, index)) {
        struct net_interface *iface = net_interface_get(ns, index);
        if (!iface || !iface->config.local_ip ||
            (gateway & iface->config.subnet_mask) !=
            (iface->config.local_ip & iface->config.subnet_mask)) continue;
        if (!selected || iface->config.subnet_mask > best_mask) {
            selected = index; best_mask = iface->config.subnet_mask;
        }
    }
    return selected;
}

/** @brief Apply an authorized IPv4 route ioctl without retaining user pointers.
 * @param ns Borrowed network, NULL for the initial network.
 * @param task Calling task for user-memory validation.
 * @param request Native route add or delete request.
 * @param address User pointer to the native route record.
 * @return Zero, negative errno or a user-memory prerequisite wait marker.
 * Success publishes changes to this network's route subscribers.
 */
static int interface_route(struct net_namespace *ns, struct task *task, uint32_t request, uint64_t address)
{
    struct rtentry input;
    int rc = socket_user_import(task, address, &input, sizeof(input));
    if (rc) return rc;
    if (input.rt_dst.sa_family != AF_INET) return -LINUX_EAFNOSUPPORT;
    uint32_t mask = net_get_u32((uint8_t *)&input.rt_genmask + 4);
    if (input.rt_genmask.sa_family != AF_INET && (input.rt_genmask.sa_family || mask))
        return -LINUX_EAFNOSUPPORT;
    if (input.rt_gateway.sa_family && input.rt_gateway.sa_family != AF_INET)
        return -LINUX_EAFNOSUPPORT;
    if ((input.rt_flags & ~(RTF_UP | RTF_GATEWAY | RTF_HOST)) || input.rt_metric < 0)
        return -LINUX_EOPNOTSUPP;
    struct net_ipv4_route route = {
        .destination = net_get_u32((uint8_t *)&input.rt_dst + 4), .mask = mask,
        .gateway = input.rt_gateway.sa_family == AF_INET ?
            net_get_u32((uint8_t *)&input.rt_gateway + 4) : 0,
        .metric = (uint32_t)input.rt_metric, .flags = input.rt_flags,
    };
    if ((route.flags & RTF_HOST) && !route.mask) route.mask = UINT32_MAX;
    if (input.rt_dev) {
        char name[NET_IF_NAME_LEN] = {0};
        bool terminated = false;
        for (uint32_t i = 0; i < sizeof(name); ++i) {
            if (input.rt_dev > UINT64_MAX - i) return -LINUX_EFAULT;
            rc = socket_user_import(task, input.rt_dev + i, &name[i], 1);
            if (rc) return rc;
            if (!name[i]) { terminated = true; break; }
        }
        if (!terminated) return -LINUX_EINVAL;
        route.ifindex = net_interface_index(ns, name);
        if (!route.ifindex) return -LINUX_ENODEV;
    } else if (route.gateway) route.ifindex = interface_for_gateway(ns, route.gateway);
    else if (request == SIOCDELRT && !route.mask) {
        for (uint32_t index = net_interface_next(ns, NET_IF_LOOPBACK); index;
             index = net_interface_next(ns, index)) {
            struct net_interface *iface = net_interface_get(ns, index);
            if (iface && iface->config.gateway_ip) { route.ifindex = index; break; }
        }
    } else {
        struct net_ipv4_path path;
        if (!net_ipv4_route_lookup(ns, route.destination, 0, 0, &path)) route.ifindex = path.ifindex;
    }
    if (!route.ifindex) return -LINUX_ENETUNREACH;
    if (request == SIOCDELRT && !route.mask && !route.gateway) {
        struct net_interface *iface = net_interface_get(ns, route.ifindex);
        if (!iface || !iface->config.gateway_ip) return -LINUX_ESRCH;
        route.gateway = iface->config.gateway_ip;
        route.flags |= RTF_GATEWAY;
    }
    rc = net_ipv4_route_update(ns, &route, request == SIOCDELRT, false);
    if (!rc) {
        if (!ns && route.ifindex != NET_IF_LOOPBACK) net_arp_cache_clear_on(route.ifindex);
        netlink_network_changed(ns);
    }
    return rc;
}

/** @copydoc net_interface_configure_ipv4 */
int net_interface_configure_ipv4(struct net_namespace *ns, uint32_t index, uint32_t address,
                                 uint32_t mask, uint32_t broadcast)
{
    const struct net_ipv4_address_state policy = {
        .flags = IFA_F_PERMANENT,
        .scope = index == NET_IF_LOOPBACK ? RT_SCOPE_HOST : RT_SCOPE_UNIVERSE,
    };
    return net_interface_set_ipv4(ns, index, address, mask, broadcast, &policy);
}

/** @copydoc net_interface_set_ipv4 */
int net_interface_set_ipv4(struct net_namespace *ns, uint32_t index, uint32_t address,
                           uint32_t mask, uint32_t broadcast,
                           const struct net_ipv4_address_state *policy)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return index == NET_IF_LOOPBACK ? -LINUX_EOPNOTSUPP : -LINUX_ENODEV;
    if (!policy || ((~mask) & ((~mask) + 1u)) || address >= 0xe0000000u ||
        (policy->valid_until && policy->preferred_until > policy->valid_until)) return -LINUX_EINVAL;
    iface->config.local_ip = address;
    iface->config.subnet_mask = mask;
    iface->broadcast = broadcast;
    iface->ipv4_address = address ? *policy : (struct net_ipv4_address_state){0};
    if (!address) iface->config.gateway_ip = 0;
    iface->config.source = address ? RELIEFOS_NET_CONFIG_SOURCE_STATIC : RELIEFOS_NET_CONFIG_SOURCE_NONE;
    iface->config.lease_seconds = iface->config.dhcp_server_ip = 0;
    if (!ns && index != NET_IF_LOOPBACK) net_arp_cache_clear_on(index);
    netlink_network_changed(ns);
    return 0;
}

/** @copydoc net_interface_ipv4_poll */
void net_interface_ipv4_poll(struct net_namespace *ns)
{
    uint64_t now = time_uptime_ms();
    for (uint32_t index = net_interface_next(ns, 0); index;
         index = net_interface_next(ns, index)) {
        struct net_interface *iface = net_interface_get(ns, index);
        if (!iface || !iface->config.local_ip) continue;
        struct net_ipv4_address_state *policy = &iface->ipv4_address;
        if (policy->valid_until && policy->valid_until != UINT64_MAX && now >= policy->valid_until) {
            (void)net_interface_configure_ipv4(ns, index, 0, 0, 0);
        } else if (!(policy->flags & IFA_F_DEPRECATED) && policy->preferred_until &&
                   policy->preferred_until != UINT64_MAX && now >= policy->preferred_until) {
            policy->flags |= IFA_F_DEPRECATED;
            netlink_network_changed(ns);
        }
    }
}

/** @brief Import only the selected ethtool operand and export its exact size.
 * @param ns Network retained by the socket. @param task Current caller.
 * @param iface Resolved interface under network execution ownership.
 * @param address User pointer from ifr_data. No provider pin spans a page-in.
 * @return Zero, negative errno or the socket copy prerequisite wait marker.
 */
static int interface_ethtool(struct net_namespace *ns, struct task *task,
                             struct net_interface *iface, uint64_t address)
{
    uint32_t cmd;
    int rc = socket_user_import(task, address, &cmd, sizeof(cmd));
    if (rc) return rc;
    union {
        struct ethtool_drvinfo driver;
        struct ethtool_value link;
        struct { uint32_t cmd, size; uint8_t data[6]; } mac;
    } out = {0};
    uint32_t length;
    switch (cmd) {
    case ETHTOOL_GLINK:
        out.link.cmd = cmd;
        out.link.data = net_interface_is_ready(ns, iface->index);
        length = sizeof(out.link);
        break;
    case ETHTOOL_GDRVINFO: {
        out.driver.cmd = cmd;
        const struct reliefos_system_info *system = reliefnt_system_info();
        if (system) net_memcpy(out.driver.version, system->kernel_version,
                               sizeof(out.driver.version) - 1);
        if (iface->peer) net_memcpy(out.driver.driver, "veth", 5);
        else {
            if (!iface->device.present) return -LINUX_EOPNOTSUPP;
            rc = netdev_get_drvinfo(iface->index, &out.driver);
            if (rc) return rc;
        }
        length = sizeof(out.driver);
        break;
    }
    case ETHTOOL_GPERMADDR: {
        uint32_t capacity;
        rc = socket_user_import(task, address + sizeof(cmd), &capacity, sizeof(capacity));
        if (rc) return rc;
        if (capacity < sizeof(out.mac.data)) return -525; /* Linux ETOOSMALL */
        out.mac.cmd = cmd;
        out.mac.size = sizeof(out.mac.data);
        net_memcpy(out.mac.data, iface->device.mac, sizeof(out.mac.data));
        length = sizeof(struct ethtool_perm_addr) + sizeof(out.mac.data);
        break;
    }
    default: return -LINUX_EOPNOTSUPP;
    }
    rc = socket_user_prepare(task, address, length, true);
    if (rc) return rc;
    if (!user_range_writable(address, length)) return -LINUX_EFAULT;
    net_memcpy((void *)(uintptr_t)address, &out, length);
    return 0;
}

/** @copydoc net_interface_ioctl */
int net_interface_ioctl(struct net_namespace *ns, uint32_t request, uint64_t address)
{
    bool change = request == SIOCSIFFLAGS || request == SIOCSIFNAME || request == SIOCSIFADDR ||
        request == SIOCSIFNETMASK || request == SIOCSIFBRDADDR ||
        request == SIOCSIFMTU || request == SIOCADDRT || request == SIOCDELRT;
    struct task *task = sched_current_task();
    if (change && !task_ns_capable(task, ns ? ns->user_ns : NULL, CAP_NET_ADMIN))
        return -LINUX_EPERM;
    if (request == SIOCADDRT || request == SIOCDELRT)
        return interface_route(ns, task, request, address);
    if (request == SIOCGIFCONF) return interface_conf(ns, task, address);
    switch (request) {
    case SIOCGIFNAME: case SIOCGIFINDEX: case SIOCGIFHWADDR: case SIOCGIFFLAGS:
    case SIOCSIFFLAGS: case SIOCGIFADDR: case SIOCSIFADDR: case SIOCGIFNETMASK:
    case SIOCSIFNETMASK: case SIOCGIFBRDADDR: case SIOCSIFBRDADDR: case SIOCGIFMTU:
    case SIOCSIFMTU: case SIOCSIFNAME: case SIOCGIFTXQLEN: case SIOCETHTOOL: break;
    default: return -LINUX_ENOTTY;
    }
    struct ifreq req;
    int rc = socket_user_import(task, address, &req, sizeof(req));
    if (rc) return rc;
    if (!change && request != SIOCETHTOOL) {
        rc = socket_user_prepare(task, address, sizeof(req), true);
        if (rc) return rc;
        if (!user_range_writable(address, sizeof(req))) return -LINUX_EFAULT;
    }
    uint32_t index;
    if (request == SIOCGIFNAME) {
        index = (uint32_t)req.ifr_ifindex;
        if (!net_interface_name(ns, index, req.ifr_name)) return -LINUX_ENODEV;
        net_memcpy((void *)(uintptr_t)address, &req, sizeof(req));
        return 0;
    }
    req.ifr_name[IFNAMSIZ - 1] = 0;
    index = net_interface_index(ns, req.ifr_name);
    if (!index) return -LINUX_ENODEV;
    bool loop = index == NET_IF_LOOPBACK;
    struct net_interface *iface = net_interface_get(ns, index);
    switch (request) {
    case SIOCETHTOOL: return interface_ethtool(ns, task, iface, (uintptr_t)req.ifr_data);
    case SIOCSIFNAME:
        req.ifr_newname[IFNAMSIZ - 1] = 0;
        return net_interface_rename(ns, index, (const char *)req.ifr_newname);
    case SIOCGIFINDEX: req.ifr_ifindex = (int32_t)index; break;
    case SIOCGIFHWADDR:
        net_memzero(&req.data, sizeof(req.data));
        req.ifr_hwaddr.sa_family = loop ? 772 : 1;
        if (!loop) net_memcpy(req.ifr_hwaddr.sa_data, net_interface_mac(ns, index), 6);
        break;
    case SIOCGIFFLAGS:
        req.ifr_flags = (loop ? IFF_LOOPBACK : IFF_BROADCAST | IFF_MULTICAST) |
            (net_interface_is_up(ns, index) ? IFF_UP : 0) |
            (net_interface_is_ready(ns, index) ? IFF_RUNNING : 0);
        break;
    case SIOCSIFFLAGS: {
        uint32_t allowed = IFF_UP | IFF_RUNNING | (loop ? IFF_LOOPBACK : IFF_BROADCAST | IFF_MULTICAST);
        if ((uint16_t)req.ifr_flags & ~allowed) return -LINUX_EOPNOTSUPP;
        bool up = !!(req.ifr_flags & IFF_UP);
        if (net_interface_is_up(ns, index) != up) {
            rc = net_interface_set_up(ns, index, up);
            if (rc) return rc;
            netlink_network_changed(ns);
        }
        break;
    }
    /* Frames go directly to the driver's bounded DMA ring. There is no
     * separate software transmit backlog to report through this ioctl. */
    case SIOCGIFTXQLEN: req.ifr_qlen = 0; break;
    case SIOCGIFMTU: req.ifr_mtu = (int32_t)net_interface_mtu(iface); break;
    case SIOCSIFMTU:
        if (req.ifr_mtu < 0) return -LINUX_EINVAL;
        rc = net_interface_set_mtu(iface, (uint32_t)req.ifr_mtu);
        if (rc) return rc;
        netlink_network_changed(ns);
        break;
    default: {
        struct reliefos_net_config config;
        rc = net_interface_get_config(ns, index, &config);
        if (rc) return rc;
        if (change) {
            if (req.ifr_addr.sa_family != AF_INET) return -LINUX_EAFNOSUPPORT;
            uint32_t ip = net_get_u32((uint8_t *)&req.ifr_addr + 4);
            if (request == SIOCSIFNETMASK && ((~ip) & ((~ip) + 1u))) return -LINUX_EINVAL;
            if (request == SIOCSIFADDR && ip >= 0xe0000000u) return -LINUX_EINVAL;
            uint32_t local = request == SIOCSIFADDR ? ip : iface->config.local_ip;
            uint32_t mask = request == SIOCSIFNETMASK ? ip : iface->config.subnet_mask;
            uint32_t broadcast = request == SIOCSIFBRDADDR ? ip : local | ~mask;
            rc = net_interface_configure_ipv4(ns, index,local,mask,broadcast);
            if (rc) return rc;
        } else {
            if (!config.local_ip) return -LINUX_EADDRNOTAVAIL;
            uint32_t value = request == SIOCGIFADDR ? config.local_ip :
                request == SIOCGIFNETMASK ? config.subnet_mask : loop ? 0 : iface->broadcast;
            net_memzero(&req.data, sizeof(req.data));
            req.ifr_addr.sa_family = AF_INET;
            net_put_u32((uint8_t *)&req.ifr_addr + 4, value);
        }
        break;
    }
    }
    if (!change) net_memcpy((void *)(uintptr_t)address, &req, sizeof(req));
    return 0;
}

/** @copydoc net_interface_ready */
bool net_interface_ready(void)
{
    struct net_namespace *ns = NULL;
    uint32_t index = net_interface_next(ns, NET_IF_LOOPBACK);
    return index && net_interface_is_ready(ns, index);
}

/** @copydoc net_interface_present */
bool net_interface_present(void)
{
    struct net_namespace *ns = NULL;
    return net_interface_next(ns, NET_IF_LOOPBACK) != 0;
}

/** @copydoc net_interface_admin_up */
bool net_interface_admin_up(void)
{
    struct net_namespace *ns = NULL;
    uint32_t index = net_interface_next(ns, NET_IF_LOOPBACK);
    return index && net_interface_is_up(ns, index);
}
