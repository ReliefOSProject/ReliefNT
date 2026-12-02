/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/heap.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_nexthop.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/netlink.h>
#include <linux/errno.h>

/* All state is serialized by the existing network execution owner. */
static struct net_interface *interfaces;
static struct reliefos_net_config fallback_config;
static bool fallback_up = true;
static struct net_interface initial_loopback = {
    .index = NET_IF_LOOPBACK, .up = true,
    .config = {.local_ip = 0x7f000001u, .subnet_mask = 0xff000000u},
};

/** @brief Format the registration-time Ethernet name without retained state.
 * @param index Candidate Ethernet unit plus two. @param out Fixed name output.
 */
static void interface_default_name(uint32_t index, char out[NET_IF_NAME_LEN])
{
    struct text_stream text = {.buffer = out, .capacity = NET_IF_NAME_LEN - 1};
    text_string(&text, "eth");
    text_unsigned(&text, index - 2);
    out[text.written] = 0;
}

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
    uint32_t candidate = index;
    do {
        interface_default_name(candidate, iface->name);
        ++candidate;
        if (candidate < 2) candidate = 2;
    } while (net_interface_index(NULL, iface->name));
    iface->name_assign_type = 1;
    netdev_get_info(index, &iface->device);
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
    net_nexthops_remove_interface(NULL, index);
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
    struct net_interface *iface = net_interface_get(ns, index);
    if (!out || !iface) return false;
    __builtin_memset(out, 0, NET_IF_NAME_LEN);
    if (iface->name[0]) {
        __builtin_memcpy(out, iface->name, NET_IF_NAME_LEN);
    } else if (index == NET_IF_LOOPBACK) {
        out[0] = 'l'; out[1] = 'o';
    } else {
        interface_default_name(index, out);
    }
    return true;
}

/** @copydoc net_interface_device_path */
int net_interface_device_path(struct net_namespace *ns,uint32_t index,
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
static void interface_uevent(struct net_namespace *ns, uint32_t index,
                             const char *action, const char *uuid, const char *old_path)
{
    char path[NET_IF_DEVICE_PATH_LEN],name[NET_IF_NAME_LEN],properties[256];
    if(net_interface_device_path(ns,index,path) || !net_interface_name(ns,index,name))return;
    struct text_stream text={.buffer=properties,.capacity=sizeof(properties)};
    text_string(&text,"INTERFACE=");text_string(&text,name);text_bytes(&text,"",1);
    text_string(&text,"IFINDEX=");text_unsigned(&text,index);text_bytes(&text,"",1);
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
void net_interface_uevent(struct net_namespace *ns, uint32_t index,
                          const char *action, const char *uuid)
{
    interface_uevent(ns, index, action, uuid, NULL);
}

/** @copydoc net_interface_index */
uint32_t net_interface_index(struct net_namespace *ns, const char *name)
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

/** @copydoc net_interface_rename */
int net_interface_rename(struct net_namespace *ns, uint32_t index, const char *name)
{
    struct net_interface *iface = net_interface_get(ns, index);
    if (!iface) return -LINUX_ENODEV;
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
    char current[NET_IF_NAME_LEN], candidate[NET_IF_NAME_LEN] = {0};
    net_interface_name(ns, index, current);
    if (!__builtin_strcmp(current, name)) return 0;
    __builtin_memcpy(candidate, name, length + 1);
    if (format) {
        unsigned unit = 0;
        for (; unit < 32768; ++unit) {
            struct text_stream text = {.buffer = candidate, .capacity = sizeof(candidate) - 1};
            text_bytes(&text, name, (uint32_t)(format - name));
            text_unsigned(&text, unit);
            text_string(&text, format + 2);
            candidate[text.written] = 0;
            if (!net_interface_index(ns, candidate)) break;
        }
        if (unit == 32768) return -LINUX_ENFILE;
    } else if (net_interface_index(ns, candidate)) {
        return -LINUX_EEXIST;
    }
    char old_path[NET_IF_DEVICE_PATH_LEN];
    net_interface_device_path(ns, index, old_path);
    __builtin_memset(iface->name, 0, sizeof(iface->name));
    __builtin_memcpy(iface->name, candidate, __builtin_strlen(candidate) + 1);
    iface->name_assign_type = 4;
    interface_uevent(ns, index, "move", NULL, old_path);
    netlink_network_changed(ns);
    return 0;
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
