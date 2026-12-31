#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "modules/network.h"

static struct task_struct current;
#ifndef NET_INTERFACE_TEST_EXTERNAL_ALLOC
void *kernel_malloc(size_t size) { return malloc(size); }
void kernel_free(void *memory) { free(memory); }
#endif
struct task_struct *sched_current_task(void) { return &current; }
static bool nic_present=true, nic_carrier=true;
static struct net_device nic = {.name = "eth0", .ifindex = 2, .mtu = 1500};
struct net init_net = {
    .loopback = {.index = NET_IF_LOOPBACK, .up = true,
                 .config = {.local_ip = 0x7f000001, .subnet_mask = 0xff000000}},
};

struct net_device *__dev_get_by_index(struct net *net, int index)
{
    assert(!net || net == &init_net);
    return nic_present && index == nic.ifindex ? &nic : NULL;
}

struct net_device *dev_get_by_index(struct net *net, int index)
{
    return __dev_get_by_index(net, index);
}

void dev_put(struct net_device *dev) { assert(!dev || dev == &nic); }

int dev_open(struct net_device *dev, struct netlink_ext_ack *ack)
{
    assert(dev == &nic && !ack);
    set_bit(__LINK_STATE_START, &dev->state);
    return 0;
}

void dev_close(struct net_device *dev)
{
    assert(dev == &nic);
    clear_bit(__LINK_STATE_START, &dev->state);
}

/* Driver version reporting is outside the interface ioctl cases below. */
const struct reliefos_system_info *reliefnt_system_info(void) { abort(); }
int netdev_get_drvinfo(uint32_t index, struct ethtool_drvinfo *out)
{ (void)index; (void)out; abort(); }

void net_ipv6_link_changed(bool up) { (void)up; }
int net_ipv6_link_changed_on(struct net *ns, uint32_t index, bool up) { (void)ns; (void)index; (void)up; return 0; }
void netlink_network_changed(struct net *ns) { (void)ns; }
void netlink_ipv6_changed(struct net *ns) { (void)ns; }
/** @brief Accept interface notifications at the ioctl fixture's event boundary.
 * @param ns Borrowed network. @param action Kernel action. @param devpath Device path.
 * @param subsystem Expected network class. @param properties Copied environment.
 * @param length Environment bytes including the final terminator.
 */
void netlink_uevent_network(struct net *ns, const char *action,
                            const char *devpath, const char *subsystem,
                            const char *properties, uint32_t length)
{
    (void)ns;
    assert(action && devpath && !strcmp(subsystem, "net"));
    assert(properties && length && properties[length - 1] == 0);
}
void net_ipv6_nexthop_changed(struct net *ns, uint32_t id,
                              const struct net_nexthop *value)
{ (void)ns; (void)id; (void)value; }
void netlink_nexthop_changed(struct net *ns, const struct net_nexthop *value, bool deleted)
{ (void)ns; (void)value; (void)deleted; }
void net_udp_error_input(struct net *ns, uint32_t index,
                          const uint8_t *packet, uint32_t length,
                          const struct sock_extended_err *error,
                          const struct sockaddr_storage *offender)
{ (void)ns; (void)index; (void)packet; (void)length; (void)error; (void)offender; abort(); }
uint32_t netdev_next(uint32_t after) { return nic_present && after < 2 ? 2 : 0; }
int netdev_is_ready(uint32_t index) { return index == 2 && nic_present && nic_carrier; }
const uint8_t *netdev_mac(uint32_t index)
{ static const uint8_t mac[6] = {2,3,4,5,6,7}; (void)index; return mac; }
void netdev_describe(struct net_device *dev, struct netdev_identity *info)
{
    assert(dev == &nic);
    *info = (struct netdev_identity){.present = nic_present, .active = netdev_is_ready(dev->ifindex)};
    memcpy(info->mac, netdev_mac(dev->ifindex), sizeof(info->mac));
}
void netdev_get_info(uint32_t index, struct netdev_identity *info)
{ if (index == 2) netdev_describe(&nic, info); else memset(info,0,sizeof(*info)); }
bool user_range_ok(uint64_t address, uint64_t size) { return address >= 4096 && size <= 4096; }
bool user_range_writable(uint64_t address, uint64_t size) { return user_range_ok(address, size); }
int user_range_readable(uint64_t address, uint64_t size) { return user_range_ok(address, size) ? 0 : -LINUX_EFAULT; }
static int call(unsigned command, struct ifreq *req) { return net_interface_ioctl(NULL, command, (uintptr_t)req); }
int main(void)
{
    set_bit(__LINK_STATE_START, &nic.state);
    assert(!net_interface_register(2));
    struct ifreq req = {.ifr_name = "eth0"};
    assert(call(SIOCGIFINDEX, &req) == 0 && req.data.value == 2);
    assert(call(SIOCGIFHWADDR, &req) == 0 && req.data.addr.sa_family == 1 && req.data.addr.sa_data[0] == 2);
    req.data.addr.sa_family = AF_INET;
    net_put_u32((uint8_t *)&req.data.addr + 4, 0x0a00020f);
    assert(call(SIOCSIFADDR, &req) == -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    assert(call(SIOCSIFADDR, &req) == 0 && net_config.local_ip == 0x0a00020f);
    net_put_u32((uint8_t *)&req.data.addr + 4, 0xff00ff00);
    assert(call(SIOCSIFNETMASK, &req) == -LINUX_EINVAL);
    net_put_u32((uint8_t *)&req.data.addr + 4, 0xffffff00);
    assert(call(SIOCSIFNETMASK, &req) == 0 && net_config.subnet_mask == 0xffffff00);
    assert(call(SIOCGIFBRDADDR, &req) == 0);
    assert(net_get_u32((uint8_t *)&req.data.addr + 4) == 0x0a0002ff);
    struct rtentry rt = {.rt_dst.sa_family = AF_INET, .rt_gateway.sa_family = AF_INET,
        .rt_genmask.sa_family = 0, .rt_flags = 3};
    net_put_u32((uint8_t *)&rt.rt_gateway + 4, 0x0a000202);
    assert(net_interface_ioctl(NULL, SIOCADDRT, (uintptr_t)&rt) == 0);
    assert(net_config.gateway_ip == 0x0a000202);
    assert(net_interface_ioctl(NULL, SIOCADDRT, (uintptr_t)&rt) == -LINUX_EEXIST);
    assert(net_interface_ioctl(NULL, SIOCDELRT, (uintptr_t)&rt) == 0);
    assert(net_interface_ioctl(NULL, SIOCDELRT, (uintptr_t)&rt) == -LINUX_ESRCH);
    struct ifreq output[2];
    struct ifconf conf = {.ifc_len = sizeof(output), .ifc_buf = (char *)output};
    assert(net_interface_ioctl(NULL, SIOCGIFCONF, (uintptr_t)&conf) == 0);
    assert(conf.ifc_len == sizeof(output) && !strcmp(output[0].ifr_name, "lo") &&
           !strcmp(output[1].ifr_name, "eth0"));
    assert(net_get_u32((uint8_t *)&output[1].data.addr + 4) == 0x0a00020f);
    req.data.flags = 0;
    assert(call(SIOCSIFFLAGS, &req) == 0 && !net_interface_ready() && !netif_running(&nic));
    req.data.flags = IFF_UP;
    assert(call(SIOCSIFFLAGS, &req) == 0 && net_interface_ready() && netif_running(&nic));
    nic_carrier=false;
    assert(call(SIOCGIFINDEX,&req)==0 && req.data.value==2);
    assert(call(SIOCGIFNAME,&req)==0 && !strcmp(req.ifr_name,"eth0"));
    assert(call(SIOCGIFFLAGS,&req)==0 && (req.data.flags&IFF_UP) &&
           !(req.data.flags&IFF_RUNNING) && !net_interface_ready());
    req.data.flags=0;
    assert(call(SIOCSIFFLAGS,&req)==0);
    req.data.flags=IFF_UP;
    assert(call(SIOCSIFFLAGS,&req)==0);
    assert(call(SIOCGIFMTU,&req)==0 && req.data.value==1500);
    conf.ifc_len=sizeof(output);
    assert(!net_interface_ioctl(NULL, SIOCGIFCONF,(uintptr_t)&conf) && conf.ifc_len==sizeof(output));
    nic_present=false;
    net_interface_remove(2);
    assert(call(SIOCGIFINDEX,&req)==-LINUX_ENODEV);
    conf.ifc_len=sizeof(output);
    assert(!net_interface_ioctl(NULL, SIOCGIFCONF,(uintptr_t)&conf) && conf.ifc_len==sizeof(struct ifreq));
    nic_present=nic_carrier=true;
    assert(!net_interface_register(2));
    strcpy(req.ifr_name, "absent");
    assert(call(SIOCGIFINDEX, &req) == -LINUX_ENODEV);
    assert(net_interface_ioctl(NULL, SIOCGIFINDEX, 0) == -LINUX_EFAULT);
    net_interface_remove(2);
    puts("PASS real kernel interface ioctl permissions, address/mask, route, enumeration, up/down");
}
