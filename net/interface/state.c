/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/heap.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_ipv6.h>
#include <linux/errno.h>

/* All state is serialized by the existing network execution owner. */
static struct net_interface *interfaces;
static struct reliefos_net_config fallback_config;
static bool fallback_up = true;
static struct net_interface initial_loopback = {
    .index = NET_IF_LOOPBACK, .up = true,
    .config = {.local_ip = 0x7f000001u, .subnet_mask = 0xff000000u},
};

/** @copydoc net_interface_register */
int net_interface_register(uint32_t index)
{
    if (index <= NET_IF_LOOPBACK) return -LINUX_EINVAL;
    struct net_interface **slot = &interfaces;
    while (*slot && (*slot)->index < index) slot = &(*slot)->next;
    if (*slot && (*slot)->index == index) return 0;
    struct net_interface *iface = kernel_malloc(sizeof(*iface));
    if (!iface) return -LINUX_ENOMEM;
    __builtin_memset(iface, 0, sizeof(*iface));
    iface->index = index;
    iface->up = true;
    iface->next = *slot;
    *slot = iface;
    return 0;
}

/** @copydoc net_interface_remove */
void net_interface_remove(uint32_t index)
{
    struct net_interface **slot = &interfaces;
    while (*slot && (*slot)->index != index) slot = &(*slot)->next;
    if (!*slot) return;
    struct net_interface *iface = *slot;
    net_ipv4_routes_remove_interface(NULL, index);
    *slot = iface->next;
    kernel_free(iface);
}

/** @copydoc net_interface_get */
struct net_interface *net_interface_get(struct net_namespace *ns, uint32_t index)
{
    if (index == NET_IF_LOOPBACK) return ns ? &ns->loopback : &initial_loopback;
    for (struct net_interface *iface = ns ? ns->interfaces : interfaces; iface; iface = iface->next)
        if (iface->index == index) return iface;
    return NULL;
}

/** @copydoc net_interface_next */
uint32_t net_interface_next(struct net_namespace *ns, uint32_t after)
{
    if (after < NET_IF_LOOPBACK) return NET_IF_LOOPBACK;
    for (struct net_interface *iface = ns ? ns->interfaces : interfaces; iface; iface = iface->next)
        if (iface->index > after) return iface->index;
    return 0;
}

/** @copydoc net_interface_exists */
bool net_interface_exists(struct net_namespace *ns, uint32_t index)
{
    return index == NET_IF_LOOPBACK || net_interface_get(ns, index) != NULL;
}

/** @copydoc net_interface_name */
bool net_interface_name(struct net_namespace *ns, uint32_t index, char out[NET_IF_NAME_LEN])
{
    if (!out || !net_interface_exists(ns, index)) return false;
    __builtin_memset(out, 0, NET_IF_NAME_LEN);
    if (index == NET_IF_LOOPBACK) {
        out[0] = 'l'; out[1] = 'o';
        return true;
    }
    out[0] = 'e'; out[1] = 't'; out[2] = 'h';
    uint32_t value = index - 2, count = 0;
    char digits[10];
    do { digits[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    for (uint32_t i = 0; i < count; ++i) out[3 + i] = digits[count - i - 1];
    return true;
}

/** @copydoc net_interface_index */
uint32_t net_interface_index(struct net_namespace *ns, const char *name)
{
    if (!name) return 0;
    if (!__builtin_strcmp(name, "lo")) return NET_IF_LOOPBACK;
    if (name[0] != 'e' || name[1] != 't' || name[2] != 'h' ||
        name[3] < '0' || name[3] > '9') return 0;
    if (name[3] == '0' && name[4]) return 0;
    uint32_t value = 0, i = 3;
    for (; name[i]; ++i) {
        if (i >= NET_IF_NAME_LEN - 1 || name[i] < '0' || name[i] > '9' ||
            value > (UINT32_MAX - 2u - (uint32_t)(name[i] - '0')) / 10u)
            return 0;
        value = value * 10u + (uint32_t)(name[i] - '0');
    }
    uint32_t index = value + 2u;
    return net_interface_get(ns, index) ? index : 0;
}

/** @copydoc net_interface_is_up */
bool net_interface_is_up(struct net_namespace *ns, uint32_t index)
{
    struct net_interface *iface = net_interface_get(ns, index);
    return iface && iface->up;
}

/** @copydoc net_interface_set_up */
int net_interface_set_up(struct net_namespace *ns, uint32_t index, bool up)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
    int rc = net_ipv6_link_changed_on(ns, index, up);
    if (rc) return rc;
    if (index == NET_IF_LOOPBACK && up && !iface->config.local_ip) {
        iface->config.local_ip = 0x7f000001u;
        iface->config.subnet_mask = 0xff000000u;
    }
    iface->up = up;
    return 0;
}

/** @copydoc net_interface_is_ready */
bool net_interface_is_ready(struct net_namespace *ns, uint32_t index)
{
    struct net_interface *iface = net_interface_get(ns, index);
    return iface && iface->up && (index == NET_IF_LOOPBACK || netdev_is_ready(index));
}

/** @copydoc net_interface_for_ipv4 */
uint32_t net_interface_for_ipv4(struct net_namespace *ns, uint32_t ip)
{
    struct net_interface *loopback = net_interface_get(ns, NET_IF_LOOPBACK);
    if ((ip >> 24) == 127 && (loopback->config.local_ip >> 24) == 127)
        return NET_IF_LOOPBACK;
    if (!ip) return 0;
    if (loopback->config.local_ip == ip) return NET_IF_LOOPBACK;
    for (struct net_interface *iface = ns ? ns->interfaces : interfaces; iface; iface = iface->next)
        if (iface->config.local_ip == ip) return iface->index;
    return 0;
}

/** @copydoc net_interface_get_config */
int net_interface_get_config(struct net_namespace *ns, uint32_t index, struct reliefos_net_config *out)
{
    if (!out) return -LINUX_EINVAL;
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
    if (index == NET_IF_LOOPBACK) { *out = iface->config; return 0; }
    struct e1000_info info = {0};
    netdev_get_info(index, &info);
    *out = iface->config;
    out->flags &= ~(RELIEFOS_NET_CONFIG_FLAG_PRESENT | RELIEFOS_NET_CONFIG_FLAG_ACTIVE |
                    RELIEFOS_NET_CONFIG_FLAG_DHCP);
    if (info.present) out->flags |= RELIEFOS_NET_CONFIG_FLAG_PRESENT;
    if (info.active && iface->up) out->flags |= RELIEFOS_NET_CONFIG_FLAG_ACTIVE;
    if (out->source == RELIEFOS_NET_CONFIG_SOURCE_DHCP) out->flags |= RELIEFOS_NET_CONFIG_FLAG_DHCP;
    __builtin_memcpy(out->mac, info.mac, sizeof(out->mac));
    return 0;
}

/** @copydoc net_interface_legacy_config */
struct reliefos_net_config *net_interface_legacy_config(void)
{
    return interfaces ? &interfaces->config : &fallback_config;
}

/** @copydoc net_interface_legacy_up */
bool *net_interface_legacy_up(void)
{
    return interfaces ? &interfaces->up : &fallback_up;
}
