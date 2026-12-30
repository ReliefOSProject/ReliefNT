/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/heap.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <net/net_namespace.h>
#include <net/addrconf.h>
#include <reliefnt/net_nexthop.h>
#include <reliefnt/net_ipv6.h>
#include <net/cfg80211.h>
#ifdef CONFIG_CFG80211
#include "../wireless/core.h"
#endif
#include <reliefnt/text_stream.h>
#include <reliefnt/netlink.h>
#include <reliefnt/random.h>
#include <linux/errno.h>

/* All state is serialized by the existing network execution owner. */
static struct net_veth_frame *veth_head;
static struct net_veth_frame **veth_tail = &veth_head;
static struct reliefos_net_config fallback_config;
static bool fallback_up = true;
/** @brief Format the registration-time link name without retained state.
 * @param index Candidate link unit plus two. @param wireless Select a station name.
 * @param out Fixed name output.
 */
static void interface_default_name(uint32_t index, bool wireless, char out[NET_IF_NAME_LEN])
{
    struct text_stream text = {.buffer = out, .capacity = NET_IF_NAME_LEN - 1};
    text_string(&text, wireless ? "wlan" : "eth");
    text_unsigned(&text, index - 2);
    out[text.written] = 0;
}

static struct net_interface **interface_slot(struct net *ns, uint32_t index)
{
    struct net_interface **slot = &(ns ? ns : &init_net)->interfaces;
    while (*slot && (*slot)->index < index) slot = &(*slot)->next;
    return slot;
}

/** @copydoc net_interface_register */
int net_interface_register(uint32_t index)
{
    if (index <= NET_IF_LOOPBACK) return -LINUX_EINVAL;
    struct net_interface **slot = interface_slot(NULL, index);
    if (*slot && (*slot)->index == index) return 0;
    struct net_interface *iface = kernel_malloc(sizeof(*iface));
    if (!iface) return -LINUX_ENOMEM;
    __builtin_memset(iface, 0, sizeof(*iface));
    iface->index = index;
    struct net_device *dev = __dev_get_by_index(&init_net, index);
    if (!dev) { kernel_free(iface); return -ENODEV; }
    iface->wlan = dev->ieee80211_ptr;
    iface->up = netif_running(dev);
    __builtin_memcpy(iface->name, dev->name, sizeof(iface->name));
    iface->name_assign_type = dev->name_assign_type;
    iface->mtu = dev->mtu;
    netdev_describe(dev, &iface->device);
    int ret = addrconf_sysctl_register(&init_net, iface->name, index, &iface->ipv6_sysctl);
    if (ret) { kernel_free(iface); return ret; }
    iface->next = *slot;
    *slot = iface;
    return 0;
}

/** @copydoc net_interface_remove */
void net_interface_remove(uint32_t index)
{
    struct net_interface **slot = &init_net.interfaces;
    while (*slot && (*slot)->index != index) slot = &(*slot)->next;
    if (!*slot) return;
    struct net_interface *iface = *slot;
    addrconf_sysctl_unregister(&iface->ipv6_sysctl);
    net_nexthops_remove_interface(NULL, index);
    net_ipv4_routes_remove_interface(NULL, index);
    *slot = iface->next;
    kernel_free(iface);
}

/** @copydoc net_interface_get */
struct net_interface *net_interface_get(struct net *ns, uint32_t index)
{
    if (index == NET_IF_LOOPBACK) return &(ns ? ns : &init_net)->loopback;
    for (struct net_interface *iface = (ns ? ns : &init_net)->interfaces; iface; iface = iface->next)
        if (iface->index == index) return iface;
    return NULL;
}

/** @copydoc net_interface_next */
uint32_t net_interface_next(struct net *ns, uint32_t after)
{
    if (after < NET_IF_LOOPBACK) return NET_IF_LOOPBACK;
    for (struct net_interface *iface = (ns ? ns : &init_net)->interfaces; iface; iface = iface->next)
        if (iface->index > after) return iface->index;
    return 0;
}

/** @copydoc net_interface_exists */
bool net_interface_exists(struct net *ns, uint32_t index)
{
    return index == NET_IF_LOOPBACK || net_interface_get(ns, index) != NULL;
}

/** @copydoc net_interface_name */
bool net_interface_name(struct net *ns, uint32_t index, char out[NET_IF_NAME_LEN])
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (!out || !iface) return false;
    __builtin_memset(out, 0, NET_IF_NAME_LEN);
    if (iface->name[0]) {
        __builtin_memcpy(out, iface->name, NET_IF_NAME_LEN);
    } else if (index == NET_IF_LOOPBACK) {
        out[0] = 'l'; out[1] = 'o';
    } else {
        interface_default_name(index, iface->wlan != NULL, out);
    }
    return true;
}

/** @copydoc net_interface_device_path */
int net_interface_device_path(struct net *ns,uint32_t index,
                               char out[NET_IF_DEVICE_PATH_LEN])
{
    out[0]=0;
    struct net_interface *iface=net_interface_get(ns,index);
    char name[NET_IF_NAME_LEN];
    if(!iface || !net_interface_name(ns,index,name))return -ENODEV;
    struct text_stream text={.buffer=out,.capacity=NET_IF_DEVICE_PATH_LEN-1};
    if(index==NET_IF_LOOPBACK || !iface->device.present)text_string(&text,"/devices/virtual");
    else {
        text_string(&text,"/devices/pci0000:00/0000:");
        text_hex(&text,iface->device.bus,2);text_string(&text,":");
        text_hex(&text,iface->device.slot,2);text_string(&text,".");
        text_hex(&text,iface->device.function,1);
    }
    text_string(&text,"/net/");text_string(&text,name);out[text.written]=0;
    return 0;
}

/** @brief Publish copied interface properties with optional synthetic or rename data.
 * @param ns Borrowed scope. @param index Live interface. @param action Valid action.
 * @param uuid Optional UUID. @param old_path Optional pre-rename canonical path.
 */
static void interface_uevent(struct net *ns, uint32_t index,
                             const char *action, const char *uuid, const char *old_path)
{
    char path[NET_IF_DEVICE_PATH_LEN],name[NET_IF_NAME_LEN],properties[256];
    if(net_interface_device_path(ns,index,path) || !net_interface_name(ns,index,name))return;
    struct text_stream text={.buffer=properties,.capacity=sizeof(properties)};
    text_string(&text,"INTERFACE=");text_string(&text,name);text_bytes(&text,"",1);
    text_string(&text,"IFINDEX=");text_unsigned(&text,index);text_bytes(&text,"",1);
    if (net_interface_get(ns, index)->wlan)
        text_bytes(&text, "DEVTYPE=wlan", sizeof("DEVTYPE=wlan"));
    if(uuid) {
        text_string(&text,"SYNTH_UUID=");text_string(&text,uuid);text_bytes(&text,"",1);
    }
    if (old_path) {
        text_string(&text, "DEVPATH_OLD=");
        text_string(&text, old_path);
        text_bytes(&text, "", 1);
    }
    if(text.position<=sizeof(properties))
        netlink_uevent_network(ns,action,path,"net",properties,text.written);
}

/** @copydoc net_interface_uevent */
void net_interface_uevent(struct net *ns, uint32_t index,
                          const char *action, const char *uuid)
{
    interface_uevent(ns, index, action, uuid, NULL);
}

/** @copydoc net_interface_index */
uint32_t net_interface_index(struct net *ns, const char *name)
{
    if (!name) return 0;
    for (uint32_t index = net_interface_next(ns, 0); index;
         index = net_interface_next(ns, index)) {
        char current[NET_IF_NAME_LEN];
        if (net_interface_name(ns, index, current) && !__builtin_strcmp(name, current))
            return index;
    }
    return 0;
}

/** @brief Select an exact or %d interface name before changing the registry. */
static int interface_choose_name(struct net *ns, const char *name,
                                 uint32_t ignore, const char *reserved,
                                 char candidate[NET_IF_NAME_LEN])
{
    if (!name || !name[0] || !__builtin_strcmp(name, ".") || !__builtin_strcmp(name, ".."))
        return -LINUX_EINVAL;
    unsigned length = 0;
    const char *format = NULL;
    for (; length < NET_IF_NAME_LEN && name[length]; ++length) {
        unsigned char c = (unsigned char)name[length];
        if (c == '/' || c == ':' || c == ' ' || (c >= '\t' && c <= '\r'))
            return -LINUX_EINVAL;
        if (c == '%') {
            if (format || length + 1 >= NET_IF_NAME_LEN || name[length + 1] != 'd')
                return -LINUX_EINVAL;
            format = name + length;
        }
    }
    if (length == NET_IF_NAME_LEN) return -LINUX_EINVAL;
    if (format) {
        unsigned unit = 0;
        for (; unit < 32768; ++unit) {
            struct text_stream text = {.buffer = candidate, .capacity = NET_IF_NAME_LEN - 1};
            text_bytes(&text, name, (uint32_t)(format - name));
            text_unsigned(&text, unit);
            text_string(&text, format + 2);
            candidate[text.written] = 0;
            if (text.position >= NET_IF_NAME_LEN) return -LINUX_ENFILE;
            uint32_t existing = net_interface_index(ns, candidate);
            if ((!existing || existing == ignore) &&
                (!reserved || __builtin_strcmp(reserved, candidate))) break;
        }
        if (unit == 32768) return -LINUX_ENFILE;
    } else {
        uint32_t existing = net_interface_index(ns, name);
        if ((existing && existing != ignore) || (reserved && !__builtin_strcmp(reserved, name)))
            return -LINUX_EEXIST;
        __builtin_memcpy(candidate, name, length + 1);
    }
    return 0;
}

/** @copydoc net_interface_rename */
int net_interface_rename(struct net *ns, uint32_t index, const char *name)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
    char current[NET_IF_NAME_LEN], candidate[NET_IF_NAME_LEN] = {0};
    int rc = interface_choose_name(ns, name, index, NULL, candidate);
    if (rc) return rc;
    net_interface_name(ns, index, current);
    if (!__builtin_strcmp(current, candidate)) return 0;
    struct ctl_table_header *new_header = NULL;
    rc = addrconf_sysctl_register(ns, candidate, index, &new_header);
    if (rc) return rc;
    addrconf_sysctl_unregister(&iface->ipv6_sysctl);
    iface->ipv6_sysctl = new_header;
    char old_path[NET_IF_DEVICE_PATH_LEN];
    net_interface_device_path(ns, index, old_path);
    __builtin_memcpy(iface->name, candidate, sizeof(iface->name));
    iface->name_assign_type = NET_NAME_RENAMED;
    if (iface->device.present) {
        struct net_device *dev = __dev_get_by_index(ns, index);
        if (dev) {
            __builtin_memcpy(dev->name, candidate, IFNAMSIZ);
            dev->name_assign_type = NET_NAME_RENAMED;
        }
    }
    interface_uevent(ns, index, "move", NULL, old_path);
    netlink_network_changed(ns);
    return 0;
}

/** @copydoc net_interface_is_up */
bool net_interface_is_up(struct net *ns, uint32_t index)
{
    struct net_interface *iface = net_interface_get(ns, index);
    return iface && iface->up;
}

/** @copydoc net_interface_set_up */
int net_interface_set_up(struct net *ns, uint32_t index, bool up)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
    struct net_device *dev = NULL;
    if (iface->device.present && iface->up != up) {
        dev = dev_get_by_index(ns, index);
        if (!dev) return -ENODEV;
        int err = up ? dev_open(dev, NULL) : 0;
        if (err) { dev_put(dev); return err; }
    }
    int rc = net_ipv6_link_changed_on(ns, index,
        up && (!iface->wlan || (iface->wlan->connected && !netif_dormant(iface->wlan->netdev))));
    if (rc) {
        if (dev && up) dev_close(dev);
        dev_put(dev);
        return rc;
    }
    if (index == NET_IF_LOOPBACK && up && !iface->config.local_ip) {
        iface->config.local_ip = 0x7f000001u;
        iface->config.subnet_mask = 0xff000000u;
    }
    iface->up = up;
    if (dev && !up) dev_close(dev);
    dev_put(dev);
    if (iface->peer && iface->peer->net_ns != ns)
        netlink_network_changed(iface->peer->net_ns);
    return 0;
}

/** @copydoc net_interface_is_ready */
bool net_interface_is_ready(struct net *ns, uint32_t index)
{
    struct net_interface *iface = net_interface_get(ns, index);
#ifdef CONFIG_CFG80211
    if (iface && iface->wlan && netif_dormant(iface->wlan->netdev)) return false;
#endif
    return iface && iface->up && net_interface_carrier(ns, index);
}

/** @copydoc net_interface_for_ipv4 */
uint32_t net_interface_for_ipv4(struct net *ns, uint32_t ip)
{
    struct net_interface *loopback = net_interface_get(ns, NET_IF_LOOPBACK);
    if ((ip >> 24) == 127 && (loopback->config.local_ip >> 24) == 127)
        return NET_IF_LOOPBACK;
    if (!ip) return 0;
    if (loopback->config.local_ip == ip) return NET_IF_LOOPBACK;
    for (struct net_interface *iface = (ns ? ns : &init_net)->interfaces; iface; iface = iface->next)
        if (iface->config.local_ip == ip) return iface->index;
    return 0;
}

/** @copydoc net_interface_get_config */
int net_interface_get_config(struct net *ns, uint32_t index, struct reliefos_net_config *out)
{
    if (!out) return -LINUX_EINVAL;
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
    if (index == NET_IF_LOOPBACK) { *out = iface->config; return 0; }
    *out = iface->config;
    out->flags &= ~(RELIEFOS_NET_CONFIG_FLAG_PRESENT | RELIEFOS_NET_CONFIG_FLAG_ACTIVE |
                    RELIEFOS_NET_CONFIG_FLAG_DHCP);
    if (iface->peer) {
        out->flags |= RELIEFOS_NET_CONFIG_FLAG_PRESENT;
        if (net_interface_carrier(ns, index)) out->flags |= RELIEFOS_NET_CONFIG_FLAG_ACTIVE;
        __builtin_memcpy(out->mac, iface->mac, sizeof(out->mac));
    } else {
        struct netdev_identity info = {0};
        netdev_get_info(index, &info);
        if (info.present) out->flags |= RELIEFOS_NET_CONFIG_FLAG_PRESENT;
        if (info.active && iface->up) out->flags |= RELIEFOS_NET_CONFIG_FLAG_ACTIVE;
        __builtin_memcpy(out->mac, info.mac, sizeof(out->mac));
    }
    if (out->source == RELIEFOS_NET_CONFIG_SOURCE_DHCP) out->flags |= RELIEFOS_NET_CONFIG_FLAG_DHCP;
    return 0;
}

/** @copydoc net_interface_legacy_config */
struct reliefos_net_config *net_interface_legacy_config(void)
{
    struct net_interface *iface = net_interface_get(NULL, netdev_next(0));
    return iface ? &iface->config : &fallback_config;
}

/** @copydoc net_interface_legacy_up */
bool *net_interface_legacy_up(void)
{
    struct net_interface *iface = net_interface_get(NULL, netdev_next(0));
    return iface ? &iface->up : &fallback_up;
}

const uint8_t *net_interface_mac(struct net *ns, uint32_t index)
{
    struct net_interface *iface = net_interface_get(ns, index);
    return iface && iface->peer ? iface->mac : netdev_mac(index);
}

static bool interface_namespace_alive(const struct net *ns)
{
    return !ns || check_net(ns);
}

bool net_interface_carrier(struct net *ns, uint32_t index)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (iface && iface->peer)
        return iface->up && iface->peer->up && interface_namespace_alive(iface->peer->net_ns);
    if (iface && iface->wlan) return iface->wlan->connected;
    return index == NET_IF_LOOPBACK || netdev_is_ready(index);
}

uint32_t net_interface_mtu(const struct net_interface *iface)
{
    if (iface && iface->index == NET_IF_LOOPBACK) return 65536;
    return iface && iface->peer ? iface->mtu : 1500;
}

int net_interface_set_mtu(struct net_interface *iface, uint32_t mtu)
{
    if (!iface->peer) return mtu == net_interface_mtu(iface) ? 0 : -LINUX_EOPNOTSUPP;
    if (mtu < 68 || mtu > 65535) return -LINUX_EINVAL;
    iface->mtu = mtu;
    return 0;
}

static bool interface_valid_mac(const uint8_t mac[6])
{
    static const uint8_t zero[6];
    return !(mac[0] & 1) && __builtin_memcmp(mac, zero, sizeof(zero));
}

int net_interface_set_mac(struct net_interface *iface, const uint8_t mac[6])
{
    if (!iface->peer) return -LINUX_EOPNOTSUPP;
    if (!interface_valid_mac(mac)) return -LINUX_EADDRNOTAVAIL;
    __builtin_memcpy(iface->mac, mac, sizeof(iface->mac));
    return 0;
}

void net_interface_counters(struct net *ns, uint32_t index, struct net_proc_counters *out)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (iface && iface->peer) *out = iface->counters;
    else netdev_counters(index, out);
}

static int veth_initialize(struct net_interface *iface, const struct net_veth_config *config,
                           const struct net_interface *reserved)
{
    struct net *ns = config->net_ns;
    iface->net_ns = ns;
    iface->up = config->up;
    int rc = interface_choose_name(ns, config->name ? config->name : "veth%d", 0,
                                   reserved ? reserved->name : NULL, iface->name);
    if (rc) return rc;
    iface->name_assign_type = config->name ? 3 : 1;
    if ((rc = net_interface_set_mtu(iface, config->mtu ? config->mtu : 1500))) return rc;
    if (config->mac) {
        if (!interface_valid_mac(config->mac)) return -LINUX_EINVAL;
        __builtin_memcpy(iface->mac, config->mac, sizeof(iface->mac));
    } else {
        rc = kernel_random_fill(iface->mac, sizeof(iface->mac));
        if (rc) return rc;
        iface->mac[0] = (iface->mac[0] & ~1u) | 2u;
    }
    uint32_t index = config->index;
    if (index && (net_interface_get(ns, index) || (reserved && reserved->index == index)))
        return -LINUX_EBUSY;
    do {
        iface->index = index ? index : (uint32_t)dev_new_index(ns);
    } while (reserved && reserved->index == iface->index);
    return addrconf_sysctl_register(ns, iface->name, iface->index, &iface->ipv6_sysctl);
}

static void interface_insert(struct net_interface *iface)
{
    struct net_interface **slot = interface_slot(iface->net_ns, iface->index);
    iface->next = *slot;
    *slot = iface;
}

int net_veth_create(const struct net_veth_config *first, const struct net_veth_config *second)
{
    struct net_interface *left = kernel_malloc(sizeof(*left));
    struct net_interface *right = kernel_malloc(sizeof(*right));
    if (!left || !right) {
        kernel_free(left);
        kernel_free(right);
        return -LINUX_ENOMEM;
    }
    *left = (struct net_interface){.peer = right};
    *right = (struct net_interface){.peer = left};
    int rc = veth_initialize(left, first, NULL);
    if (!rc) rc = veth_initialize(right, second, first->net_ns == second->net_ns ? left : NULL);
    if (rc) {
        addrconf_sysctl_unregister(&left->ipv6_sysctl);
        addrconf_sysctl_unregister(&right->ipv6_sysctl);
        kernel_free(left);
        kernel_free(right);
        return rc;
    }
    interface_insert(left);
    interface_insert(right);
    net_interface_uevent(left->net_ns, left->index, "add", NULL);
    net_interface_uevent(right->net_ns, right->index, "add", NULL);
    netlink_network_changed(left->net_ns);
    if (left->net_ns != right->net_ns) netlink_network_changed(right->net_ns);
    return 0;
}

static void veth_discard(struct net_interface *iface)
{
    struct net_veth_frame **slot = &veth_head;
    while (*slot) {
        struct net_veth_frame *frame = *slot;
        if (frame->receiver != iface) {
            slot = &frame->next;
            continue;
        }
        *slot = frame->next;
        --iface->pending_packets;
        ++iface->counters.rx_drops;
        kernel_free(frame);
    }
    veth_tail = slot;
}

static void veth_unlink(struct net_interface *iface)
{
    struct net *ns = iface->net_ns;
    uint32_t index = iface->index;
    addrconf_sysctl_unregister(&iface->ipv6_sysctl);
    veth_discard(iface);
    if (interface_namespace_alive(ns)) {
        net_interface_uevent(ns, index, "remove", NULL);
        net_arp_forget_interface(ns, index);
        net_nexthops_remove_interface(ns, index);
        net_ipv4_routes_remove_interface(ns, index);
        net_ipv6_detached_on(ns, index);
    }
    *interface_slot(ns, index) = iface->next;
}

int net_veth_delete(struct net_interface *iface)
{
    if (!iface || !iface->peer) return -LINUX_EOPNOTSUPP;
    struct net_interface *peer = iface->peer;
    struct net *ns = iface->net_ns;
    struct net *peer_ns = peer->net_ns;
    veth_unlink(iface);
    veth_unlink(peer);
    kernel_free(peer);
    kernel_free(iface);
    if (interface_namespace_alive(ns)) netlink_network_changed(ns);
    if (peer_ns != ns && interface_namespace_alive(peer_ns)) netlink_network_changed(peer_ns);
    return 0;
}

int net_veth_move(struct net_interface *iface, struct net *target, const char *name)
{
    if (!iface->peer) return -LINUX_EOPNOTSUPP;
    struct net *source = iface->net_ns;
    if (source == target) return name ? net_interface_rename(source, iface->index, name) : 0;
    char candidate[NET_IF_NAME_LEN] = {0};
    int rc = interface_choose_name(target, name ? name : iface->name, 0, NULL, candidate);
    if (rc) return rc;
    uint32_t index = iface->index;
    if (net_interface_get(target, index)) index = dev_new_index(target);
    struct ctl_table_header *new_header = NULL;
    rc = addrconf_sysctl_register(target, candidate, index, &new_header);
    if (rc) return rc;
    veth_discard(iface->peer);
    veth_unlink(iface);
    iface->ipv6_sysctl = new_header;
    iface->config = (struct reliefos_net_config){0};
    iface->ipv4_address = (struct net_ipv4_address_state){0};
    iface->broadcast = iface->default_metric = 0;
    iface->up = false;
    iface->net_ns = target;
    iface->index = index;
    if (name) iface->name_assign_type = 4;
    __builtin_memcpy(iface->name, candidate, sizeof(iface->name));
    interface_insert(iface);
    net_interface_uevent(target, index, "add", NULL);
    netlink_network_changed(source);
    netlink_network_changed(target);
    struct net *peer_ns = iface->peer->net_ns;
    if (peer_ns != source && peer_ns != target && interface_namespace_alive(peer_ns))
        netlink_network_changed(peer_ns);
    return 0;
}

/** @copydoc net_interface_transmit */
int net_interface_transmit(struct net *ns, uint32_t index, const void *data, uint32_t length)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (iface && iface->wlan && (!iface->up || !iface->wlan->connected))
        return -LINUX_ENETDOWN;
#ifdef CONFIG_CFG80211
    if (iface && !cfg80211_frame_allowed(iface->wlan, data, length)) return -LINUX_EACCES;
#endif
    if (!iface || !iface->peer) return ns ? -LINUX_ENODEV : netdev_send(index, data, length);
    if (!iface->up) return -LINUX_ENETDOWN;
    if (length < 14 || length > iface->mtu + 14) return -LINUX_EMSGSIZE;
    struct net_interface *peer = iface->peer;
    if (!net_interface_carrier(ns, index) || length > peer->mtu + 14 || peer->pending_packets >= 64) {
        ++iface->counters.tx_errors;
        return 0;
    }
    struct net_veth_frame *frame = kernel_malloc(sizeof(*frame) + length);
    if (!frame) {
        ++iface->counters.tx_errors;
        return -LINUX_ENOBUFS;
    }
    *frame = (struct net_veth_frame){.receiver = peer, .length = length};
    __builtin_memcpy(frame->data, data, length);
    *veth_tail = frame;
    veth_tail = &frame->next;
    ++peer->pending_packets;
    ++iface->counters.tx_packets;
    iface->counters.tx_bytes += length;
    return 0;
}

bool net_veth_pending(void)
{
    return veth_head != NULL;
}

struct net_veth_frame *net_veth_receive(void)
{
    struct net_veth_frame *frame = veth_head;
    if (!frame) return NULL;
    veth_head = frame->next;
    if (!veth_head) veth_tail = &veth_head;
    --frame->receiver->pending_packets;
    return frame;
}
