/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/filter.h>
#include <linux/neighbour.h>
#include <linux/nexthop.h>
#include <net/net_namespace.h>
#if __has_include("../../net/socket/netlink.c")
#include "../../net/socket/netlink.c"
#include "veth_control_fixture.h"
#include "../../net/interface/state.c"
#include "../../net/interface/routes.c"
#include "../../net/interface/ioctl.c"
#include "../../net/interface/config.c"
#include "../../net/proc.c"

static struct nsproxy namespaces;
static struct task_struct current = {.nsproxy = &namespaces};
static struct task_file files[4];
static uint32_t fd_flags[4];
static unsigned allocations, updates, link_changes;
static int allocation_fail_after = -1;
static bool additional_address;
static bool nic_ready=true;
static bool nic_present=true;
static bool neighbor_entries;
static struct {
    struct net *ns;
    uint32_t ifindex;
    int mode, error;
    unsigned updates;
} addrgen_control;

/** @brief Model address-generation controls while exercising real rtnetlink dispatch. */
int net_ipv6_control_get(struct net *ns, uint32_t index,
                         enum net_ipv6_control control, int *value)
{
    assert(control == NET_IPV6_ADDR_GEN_MODE);
    *value = ns == addrgen_control.ns && index == addrgen_control.ifindex ? addrgen_control.mode : 0;
    return 0;
}

/** @brief Capture the creating network selected by the rtnetlink control request. */
int net_ipv6_control_set(struct net *ns, uint32_t index,
                         enum net_ipv6_control control, int value)
{
    assert(control == NET_IPV6_ADDR_GEN_MODE);
    if (value > 3) return -LINUX_EINVAL;
    if (value > 1) return -LINUX_EOPNOTSUPP;
    if (addrgen_control.error) return addrgen_control.error;
    addrgen_control.ns = ns;
    addrgen_control.ifindex = index;
    addrgen_control.mode = value;
    ++addrgen_control.updates;
    return 0;
}
/* Enabled only by the scoped control regression. */
static struct {
    struct net *ns;
    struct net_ipv6_address address;
    struct net_ipv6_route route;
    bool has_address, has_route;
    unsigned mutations;
} scoped_ipv6[2];
struct net_socket *net_sockets;
struct task_struct *sched_current_task(void) { return &current; }
void *kernel_malloc(size_t bytes)
{
    if (allocation_fail_after == 0) return NULL;
    if (allocation_fail_after > 0) --allocation_fail_after;
    void *memory = calloc(1, bytes);
    if (memory) ++allocations;
    return memory;
}
void kernel_free(void *p) { if (p) { assert(allocations); --allocations; free(p); } }
uint64_t time_ticks(void) { return 100; }
static uint64_t uptime_ms = 1000;
uint64_t time_uptime_ms(void) { return uptime_ms; }
void sched_sleep_current_until(uint64_t tick) { (void)tick; }
void kernel_poll_readiness_notify(void) {}
bool user_range_ok(uint64_t address, uint64_t size) { (void)size; return address > 4096; }
bool user_range_writable(uint64_t address, uint64_t size) { return user_range_ok(address, size); }
int task_allocate_fd(struct task_struct *task, int minimum, struct task_file **out)
{
    (void)task;
    for (unsigned i = (unsigned)minimum; i < 4; ++i) if (!files[i].used) {
        files[i].used = 1; *out = &files[i]; return (int)i;
    }
    return -LINUX_EMFILE;
}
struct task_file *task_file_for_fd(struct task_struct *task, int fd)
{ (void)task; return fd >= 0 && fd < 4 && files[fd].used ? &files[fd] : NULL; }
int task_fd_set_descriptor_flags(struct task_struct *task, int fd, uint32_t flags)
{
    assert(task == &current && fd >= 0 && fd < 4 && files[fd].used);
    fd_flags[fd] = flags;
    return 0;
}
int e1000_is_ready(void) { return nic_ready; }
const uint8_t *e1000_mac(void) { static const uint8_t mac[6] = {2,3,4,5,6,7}; return mac; }
void e1000_get_info(struct netdev_identity *info) { *info = (struct netdev_identity){.present=nic_present,.active=nic_ready,.mac={2,3,4,5,6,7}}; }
uint32_t netdev_next(uint32_t after) { return nic_present && after<2 ? 2 : 0; }
int netdev_is_ready(uint32_t index) { return index==2 && nic_present && nic_ready; }
const uint8_t *netdev_mac(uint32_t index) { (void)index; return e1000_mac(); }
void netdev_get_info(uint32_t index,struct netdev_identity *info)
{ if (index==2) e1000_get_info(info); else memset(info,0,sizeof(*info)); }
static struct net_device fixture_devices[] = {
    {.ifindex = 2, .name = "eth0", .mtu = 1500,
     .state = BIT(__LINK_STATE_START), .name_assign_type = NET_NAME_ENUM},
    {.ifindex = 3, .name = "eth1", .mtu = 1500,
     .state = BIT(__LINK_STATE_START), .name_assign_type = NET_NAME_ENUM},
};

struct net_device *__dev_get_by_index(struct net *net, int index)
{
    if ((!net || net == &init_net) && index >= 2 && index <= 3 && nic_present)
        return &fixture_devices[index - 2];
    return NULL;
}

struct net_device *dev_get_by_index(struct net *net, int index)
{
    return __dev_get_by_index(net, index);
}

void dev_put(struct net_device *dev) { assert(!dev || (dev == &fixture_devices[0] || dev == &fixture_devices[1])); }

int dev_open(struct net_device *dev, struct netlink_ext_ack *ack)
{
    assert((dev == &fixture_devices[0] || dev == &fixture_devices[1]) && !ack);
    set_bit(__LINK_STATE_START, &dev->state);
    return 0;
}

void dev_close(struct net_device *dev)
{
    assert((dev == &fixture_devices[0] || dev == &fixture_devices[1]));
    clear_bit(__LINK_STATE_START, &dev->state);
}

void netdev_describe(struct net_device *dev, struct netdev_identity *out)
{
    assert((dev == &fixture_devices[0] || dev == &fixture_devices[1]));
    e1000_get_info(out);
}

int dev_new_index(struct net *net)
{
    if (!net)
        net = &init_net;
    do {
        ++net->ifindex;
    } while (__dev_get_by_index(net, net->ifindex) ||
             net_interface_get(net == &init_net ? NULL : net, net->ifindex));
    return net->ifindex;
}

const struct reliefos_system_info *reliefnt_system_info(void) { abort(); }
int netdev_get_drvinfo(uint32_t index, struct ethtool_drvinfo *info)
{ (void)index; (void)info; abort(); }
void netdev_counters(uint32_t index,struct net_proc_counters *out)
{ (void)index; memset(out,0,sizeof(*out)); }
void net_memcpy(void *dst,const void *src,uint32_t size) { memcpy(dst,src,size); }
void net_memzero(void *dst,uint32_t size) { memset(dst,0,size); }
uint32_t net_get_u32(const uint8_t *p) { return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
void net_put_u32(uint8_t *p,uint32_t value) { p[0]=value>>24;p[1]=value>>16;p[2]=value>>8;p[3]=value; }
void net_arp_cache_clear(void) {}
void net_arp_cache_clear_on(uint32_t index) { (void)index; }
/** @brief Supply copied IPv4 neighbor data for the scoped dump fixture. */
uint32_t net_ipv4_neighbors(struct net *ns, struct net_ipv4_neighbor *out,
                            uint32_t capacity)
{
    if (ns || !neighbor_entries) return 0;
    if (out && capacity) *out = (struct net_ipv4_neighbor){
        .address = 0x0a000202, .ifindex = 2, .mac = {2,3,4,5,6,7}};
    return 1;
}
/** @brief Supply copied IPv6 neighbor data for the scoped dump fixture. */
uint32_t net_ipv6_neighbors(struct net *ns, struct net_ipv6_neighbor *out,
                            uint32_t capacity)
{
    if (ns || !neighbor_entries) return 0;
    if (out && capacity) *out = (struct net_ipv6_neighbor){
        .address.s6_addr = {0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,2},
        .ifindex = 2, .state = NUD_STALE, .mac = {2,3,4,5,6,7}};
    return 1;
}
void net_ipv6_link_changed(bool up) { (void)up; ++link_changes; }
int net_ipv6_link_changed_on(struct net *ns, uint32_t index,bool up) { (void)ns; (void)index; (void)up; ++link_changes; return 0; }
void net_device_counters(struct net_proc_counters *out) { memset(out,0,sizeof(*out)); }
void net_loopback_proc_emit(struct net *ns, struct text_stream *stream)
{ (void)ns; text_string(stream, "    lo: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"); }
void net_arp_proc_emit(struct net *ns, struct text_stream *stream) { (void)ns; (void)stream; }
void net_udp_proc_emit(struct net *ns, struct text_stream *stream) { (void)ns; (void)stream; }
void net_udp6_proc_emit(struct net *ns, struct text_stream *stream) { (void)ns; (void)stream; }
void net_tcp6_proc_emit(struct net *ns, struct text_stream *stream)
{ (void)ns; text_string(stream,"tcp6\n"); }
void unix_proc_emit(struct text_stream *stream) { (void)stream; }
void net_ipv6_transport_proc_emit(struct text_stream *stream,const char *leaf)
{ text_string(stream,leaf); text_string(stream,"\n"); }
void net_ipv6_transport_proc_emit_on(struct net *ns, struct text_stream *stream,const char *leaf)
{ (void)ns; text_string(stream,leaf); text_string(stream,"\n"); }
uint32_t net_ipv6_addresses(struct net *ns, struct net_ipv6_address *out, uint32_t capacity)
{
    for (unsigned i = 0; ns && i < 2; ++i) {
        if (scoped_ipv6[i].ns != ns) continue;
        if (capacity && scoped_ipv6[i].has_address) *out = scoped_ipv6[i].address;
        return scoped_ipv6[i].has_address;
    }
    if (ns) return 0;
    struct net_ipv6_address a = {.address.s6_addr={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1},
        .ifindex=1,.prefix_length=128,.flags=NET_IPV6_ADDR_PERMANENT,.scope=RT_SCOPE_HOST,
        .preferred_until=UINT64_MAX,.valid_until=UINT64_MAX};
    if (capacity) *out = a;
    if (additional_address && capacity>1) {
        out[1]=(struct net_ipv6_address){.address.s6_addr={0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,2},
            .ifindex=2,.prefix_length=64,.flags=NET_IPV6_ADDR_TENTATIVE,.scope=RT_SCOPE_LINK,
            .preferred_until=UINT64_MAX,.valid_until=UINT64_MAX};
    }
    return 1+additional_address;
}
uint32_t net_ipv6_routes(struct net *ns, struct net_ipv6_route *out, uint32_t capacity)
{
    for (unsigned i = 0; ns && i < 2; ++i) {
        if (scoped_ipv6[i].ns != ns) continue;
        if (capacity && scoped_ipv6[i].has_route) *out = scoped_ipv6[i].route;
        return scoped_ipv6[i].has_route;
    }
    if (ns) return 0;
    struct net_ipv6_route r = {.destination.s6_addr={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1},
        .prefix_length=128,.ifindex=1,.metric=256,.valid_until=UINT64_MAX};
    if (capacity) *out = r;
    return 1;
}
int net_ipv6_address_update(struct net *ns, const struct net_ipv6_address *address, bool remove)
{
    for (unsigned i = 0; ns && i < 2; ++i) {
        if (scoped_ipv6[i].ns != ns) continue;
        assert(address->ifindex == 1 && address->prefix_length == 64);
        scoped_ipv6[i].address = *address;
        scoped_ipv6[i].has_address = !remove;
        ++scoped_ipv6[i].mutations;
        netlink_ipv6_changed(ns);
        return 0;
    }
    assert(address->ifindex == 2 && address->prefix_length == 64);
    ++updates;
    return 0;
}
int net_ipv6_route_update(struct net *ns, const struct net_ipv6_route *route, bool remove)
{
    for (unsigned i = 0; ns && i < 2; ++i) {
        if (scoped_ipv6[i].ns != ns) continue;
        assert(route->ifindex == 1 && route->prefix_length == 64);
        scoped_ipv6[i].route = *route;
        scoped_ipv6[i].has_route = !remove;
        ++scoped_ipv6[i].mutations;
        netlink_ipv6_changed(ns);
        return 0;
    }
    ++updates;
    return 0;
}

/** @brief Model IPv6 route-table mutation below the real scoped nexthop and socket entry. */
void net_ipv6_nexthop_changed(struct net *ns, uint32_t id,
                              const struct net_nexthop *next)
{
    for (unsigned i=0;i<2;++i) {
        if (scoped_ipv6[i].ns!=ns || !scoped_ipv6[i].has_route ||
            scoped_ipv6[i].route.nexthop_id!=id) continue;
        if (!next) scoped_ipv6[i].has_route=false;
        else {
            scoped_ipv6[i].route.gateway=next->gateway.ipv6;
            scoped_ipv6[i].route.ifindex=next->ifindex;
        }
    }
}

static long call(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{ return syscall_netlink(nr,a,b,c,d,e,0); }
static int send_req(int fd, const void *message, unsigned length)
{ return task_netlink_send(&files[fd],message,length,0,0,0); }
static int receive(int fd, void *buffer, unsigned capacity)
{ return task_netlink_recv(&files[fd],buffer,capacity,MSG_DONTWAIT,0,0); }

static int receive_dump(int fd, void *buffer, unsigned capacity)
{
    int count=receive(fd,buffer,capacity);
    assert(count>0 && ((struct nlmsghdr *)buffer)->nlmsg_type!=NLMSG_DONE);
    unsigned char end[sizeof(struct nlmsghdr)+sizeof(int32_t)];
    assert(receive(fd,end,sizeof(end))==sizeof(end));
    assert(((struct nlmsghdr *)(void *)end)->nlmsg_type==NLMSG_DONE);
    return count;
}

/* A route reader may stop scanning a data datagram after finding a zero-metric
 * default route. Linux delivers the dump terminator in a later datagram, so a
 * subsequent recv must still observe completion (as fastfetch expects). */
static void check_route_completion(int fd)
{
    struct { struct nlmsghdr h; struct rtmsg m; struct rtattr table; uint32_t id; } request = {
        .h={.nlmsg_len=sizeof(request),.nlmsg_type=RTM_GETROUTE,
            .nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=91},
        .m={.rtm_family=AF_INET},.table={.rta_len=8,.rta_type=RTA_TABLE},.id=RT_TABLE_MAIN};
    uint32_t gateway=net_config.gateway_ip;
    net_config.gateway_ip=0x0a000202u;
    assert(send_req(fd,&request,sizeof(request))==sizeof(request));
    unsigned char output[8192];
    int count=receive(fd,output,sizeof(output));
    assert(count>0);
    bool found=false;
    for (unsigned pos=0;pos+sizeof(struct nlmsghdr)<=(unsigned)count;) {
        struct nlmsghdr *h=(void *)(output+pos);
        assert(h->nlmsg_len>=sizeof(*h) && h->nlmsg_len<=(unsigned)count-pos);
        if (h->nlmsg_type==RTM_NEWROUTE && !((struct rtmsg *)(h+1))->rtm_dst_len) {
            found=true;
            break;
        }
        pos+=NLMSG_ALIGN(h->nlmsg_len);
    }
    assert(found);
    assert(task_netlink_poll(&files[fd],POLLIN)&POLLIN);
    assert(task_netlink_recv(&files[fd],output,1,MSG_DONTWAIT|MSG_PEEK|MSG_TRUNC,0,0)==20);
    count=receive(fd,output,sizeof(output));
    assert(count==(int)(sizeof(struct nlmsghdr)+sizeof(int32_t)));
    struct nlmsghdr *done=(void *)output;
    assert(done->nlmsg_type==NLMSG_DONE && done->nlmsg_seq==91 &&
           done->nlmsg_pid==nl_socket(&files[fd])->port && (done->nlmsg_flags&NLM_F_MULTI));
    assert(*(int32_t *)(done+1)==0);
    assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);
    assert(!(task_netlink_poll(&files[fd],POLLIN)&POLLIN));
    net_config.gateway_ip=gateway;
}

/* iproute2 retains a zero-filled reserve after the declared address request. */
static void check_netlink_datagram_tail(int fd)
{
    struct {
        struct nlmsghdr header;
        struct ifaddrmsg address;
        unsigned char reserve[128];
    } request={
        .header={.nlmsg_len=sizeof(struct nlmsghdr)+sizeof(struct ifaddrmsg),
            .nlmsg_type=RTM_GETADDR,.nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=190},
        .address={.ifa_family=AF_INET}};
    assert(sizeof(request)==152 && request.header.nlmsg_len==24);
    int sent=send_req(fd,&request,sizeof(request));
    if(sent!=(int)sizeof(request))
        fprintf(stderr,"padded RTM_GETADDR send returned %d, expected 152\n",sent);
    assert(sent==(int)sizeof(request));
    unsigned char output[8192];
    int count=receive_dump(fd,output,sizeof(output));
    struct nlmsghdr *reply=(void *)output;
    assert(count>0 && reply->nlmsg_type==RTM_NEWADDR && reply->nlmsg_seq==190);
    assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);

    /* An incomplete next header terminates parsing after the valid prefix. */
    memset(request.reserve,0xff,sizeof(request.reserve));
    assert(send_req(fd,&request,request.header.nlmsg_len+3)==(int)request.header.nlmsg_len+3);
    assert(receive_dump(fd,output,sizeof(output))>0);
    assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);

    /* Invalid complete headers are ignored, including at the datagram start. */
    const uint32_t invalid_lengths[]={0,sizeof(struct nlmsghdr)-1,sizeof(struct nlmsghdr)+1};
    for(unsigned i=0;i<sizeof(invalid_lengths)/sizeof(invalid_lengths[0]);++i) {
        struct nlmsghdr invalid={.nlmsg_len=invalid_lengths[i],.nlmsg_type=RTM_GETADDR,
            .nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=191};
        memcpy(request.reserve,&invalid,sizeof(invalid));
        unsigned bytes=request.header.nlmsg_len+sizeof(invalid);
        assert(send_req(fd,&request,bytes)==(int)bytes);
        assert(receive_dump(fd,output,sizeof(output))>0);
        assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);
        assert(send_req(fd,&invalid,sizeof(invalid))==sizeof(invalid));
        assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);
    }
    /* The final rtgenmsg needs no bytes beyond its declared unaligned length. */
    struct {struct nlmsghdr header;uint8_t family;} generic={
        .header={.nlmsg_len=sizeof(struct nlmsghdr)+1,.nlmsg_type=RTM_GETADDR,
            .nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=192},.family=AF_INET};
    assert(send_req(fd,&generic,generic.header.nlmsg_len)==(int)generic.header.nlmsg_len);
    count=receive_dump(fd,output,sizeof(output));
    reply=(void *)output;
    assert(count>0 && reply->nlmsg_type==RTM_NEWADDR && reply->nlmsg_seq==192);
    assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);
    puts("PASS netlink datagram valid prefix, padded reserve, ignored invalid tail and final alignment");
}

/** @brief Complete the bridge-specific device dump with an empty table. */
static void check_bridge_dump(int fd)
{
    struct { struct nlmsghdr header; struct ifinfomsg link; } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETLINK,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP | NLM_F_ACK, .nlmsg_seq = 95},
        .link = {.ifi_family = AF_BRIDGE}};
    unsigned char output[256];
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(receive(fd, output, sizeof(output)) == NLMSG_LENGTH(sizeof(int)));
    const struct nlmsghdr *reply = (const void *)output;
    assert(reply->nlmsg_type == NLMSG_DONE && reply->nlmsg_seq == 95);
    assert(reply->nlmsg_flags == NLM_F_MULTI && *(const int *)(reply + 1) == 0);
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    puts("PASS bridge-specific link dump completes an empty bridge table");
}

/** @brief Check real neighbor snapshots, family filters and creating-network scope. */
static void check_neighbor_dumps(int fd)
{
    struct { struct nlmsghdr header; struct ndmsg neighbor; } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETNEIGH,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP | NLM_F_ACK, .nlmsg_seq = 96}};
    unsigned char output[8192];
    neighbor_entries = true;
    const uint8_t families[] = {AF_UNSPEC, AF_INET, AF_INET6, AF_BRIDGE};
    for (unsigned i = 0; i < sizeof(families); ++i) {
        request.neighbor.ndm_family = families[i];
        assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
        if (families[i] == AF_BRIDGE) {
            assert(receive(fd, output, sizeof(output)) == NLMSG_LENGTH(sizeof(int)));
            assert(((struct nlmsghdr *)output)->nlmsg_type == NLMSG_DONE);
            continue;
        }
        int bytes = receive_dump(fd, output, sizeof(output));
        assert(bytes > 0);
        unsigned count = 0;
        for (unsigned offset = 0; offset < (unsigned)bytes;) {
            const struct nlmsghdr *header = (const void *)(output + offset);
            assert(header->nlmsg_type == RTM_NEWNEIGH && header->nlmsg_seq == 96);
            assert(header->nlmsg_flags == NLM_F_MULTI);
            const struct ndmsg *neighbor = (const void *)(header + 1);
            assert(neighbor->ndm_ifindex == 2 && neighbor->ndm_type == RTN_UNICAST);
            assert(!neighbor->ndm_flags && !neighbor->ndm_pad1 && !neighbor->ndm_pad2);
            assert(neighbor->ndm_family == (count || families[i] == AF_INET6 ? AF_INET6 : AF_INET));
            assert(neighbor->ndm_state == NUD_STALE);
            unsigned attrs = offset + NLMSG_HDRLEN + sizeof(*neighbor);
            const struct rtattr *destination = (const void *)(output + attrs);
            assert(destination->rta_type == NDA_DST);
            if (neighbor->ndm_family == AF_INET) {
                const uint8_t address[] = {10,0,2,2};
                assert(destination->rta_len == RTA_LENGTH(4));
                assert(!memcmp(destination + 1, address, sizeof(address)));
            } else {
                const uint8_t address[16] = {0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,2};
                assert(destination->rta_len == RTA_LENGTH(16));
                assert(!memcmp(destination + 1, address, sizeof(address)));
            }
            attrs += RTA_ALIGN(destination->rta_len);
            const struct rtattr *mac = (const void *)(output + attrs);
            const uint8_t expected_mac[] = {2,3,4,5,6,7};
            assert(mac->rta_type == NDA_LLADDR && mac->rta_len == RTA_LENGTH(6));
            assert(!memcmp(mac + 1, expected_mac, sizeof(expected_mac)));
            assert(attrs + RTA_ALIGN(mac->rta_len) == offset + header->nlmsg_len);
            offset += NLMSG_ALIGN(header->nlmsg_len);
            ++count;
        }
        assert(count == (families[i] == AF_UNSPEC ? 2u : 1u));
        assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    }
    request.neighbor.ndm_family = AF_UNSPEC;
    request.neighbor.ndm_ifindex = 77;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(receive(fd, output, sizeof(output)) == NLMSG_LENGTH(sizeof(int)));
    assert(((struct nlmsghdr *)output)->nlmsg_type == NLMSG_DONE);
    request.neighbor.ndm_ifindex = 0;
    request.neighbor.ndm_flags = NTF_PROXY;
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(receive(fd, output, sizeof(output)) == NLMSG_LENGTH(sizeof(int)));
    assert(((struct nlmsghdr *)output)->nlmsg_type == NLMSG_DONE);
    request.neighbor.ndm_flags = 0;
    struct net *scope;
    assert(!IS_ERR(scope = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    current.nsproxy->net_ns = scope;
    int isolated = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_ROUTE, 0, 0);
    assert(isolated >= 0);
    current.nsproxy->net_ns = NULL;
    assert(send_req(isolated, &request, sizeof(request)) == sizeof(request));
    assert(receive(isolated, output, sizeof(output)) == NLMSG_LENGTH(sizeof(int)));
    assert(((struct nlmsghdr *)output)->nlmsg_type == NLMSG_DONE);
    task_netlink_release(&files[isolated]); files[isolated] = (struct task_file){0};
    put_net(scope);
    neighbor_entries = false;
    puts("PASS neighbor dump snapshots, byte order, family/interface/proxy filters and creating scope");
}

/** @brief Complete the empty standalone nexthop table independently of inline routes. */
static void check_nexthop_dump(int fd)
{
    struct { struct nlmsghdr header; struct nhmsg nexthop; } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETNEXTHOP,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP | NLM_F_ACK, .nlmsg_seq = 97}};
    unsigned char output[256];
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(receive(fd, output, sizeof(output)) == NLMSG_LENGTH(sizeof(int)));
    const struct nlmsghdr *reply = (const void *)output;
    assert(reply->nlmsg_type == NLMSG_DONE && reply->nlmsg_seq == 97);
    assert(reply->nlmsg_flags == NLM_F_MULTI && *(const int *)(reply + 1) == 0);
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    puts("PASS standalone nexthop table completes without inventing route objects");
}

static void check_dump_boundaries(int fd)
{
    struct { struct nlmsghdr h; struct ifaddrmsg m; } request = {
        .h={.nlmsg_len=sizeof(request),.nlmsg_type=RTM_GETADDR,
            .nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=92},
        .m={.ifa_family=AF_INET,.ifa_index=77}};
    unsigned char output[8192];
    /* An empty dump still completes; an invalid request only returns an error. */
    assert(send_req(fd,&request,sizeof(request))==sizeof(request));
    assert(receive(fd,output,sizeof(output))==20);
    assert(((struct nlmsghdr *)output)->nlmsg_type==NLMSG_DONE);
    assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);
    request.m.ifa_family=255;
    assert(send_req(fd,&request,sizeof(request))==sizeof(request));
    assert(receive(fd,output,sizeof(output))>0);
    assert(((struct nlmsghdr *)output)->nlmsg_type==NLMSG_ERROR);
    assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);
    request.m.ifa_family=AF_INET; request.m.ifa_index=0;
    unsigned accepted=0;
    int rc;
    while ((rc=send_req(fd,&request,sizeof(request)))==(int)sizeof(request))
        assert(++accepted <= 8);
    assert(rc==-LINUX_ENOBUFS && accepted);
    for (unsigned i=0;i<accepted;++i) assert(receive_dump(fd,output,sizeof(output))>0);
    assert(receive(fd,output,sizeof(output))==-LINUX_EAGAIN);
    assert(nl_socket(&files[fd])->queued_bytes==0);
}

/** @brief Keep explicit and automatic netlink port bindings in their creating scope. */
static void check_netlink_namespace_ports(void)
{
    const int protocols[] = {NETLINK_ROUTE, NETLINK_KOBJECT_UEVENT, NETLINK_GENERIC};
    for (unsigned i = 0; i < sizeof(protocols) / sizeof(protocols[0]); ++i) {
        struct net *scope;
        assert(!IS_ERR(scope = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
        const struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_pid = 42};
        const struct sockaddr_nl automatic = {.nl_family = AF_NETLINK};
        int initial = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        assert(initial >= 0);
        assert(!call(__NR_bind, initial, (uintptr_t)&address, sizeof(address), 0, 0));
        current.nsproxy->net_ns = scope;
        int isolated = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        int duplicate = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        assert(isolated >= 0 && duplicate >= 0);
        assert(!call(__NR_bind, isolated, (uintptr_t)&address, sizeof(address), 0, 0));
        assert(call(__NR_bind, duplicate, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRINUSE);
        current.pid = 42;
        assert(!call(__NR_bind, duplicate, (uintptr_t)&automatic, sizeof(automatic), 0, 0));
        struct sockaddr_nl assigned = {0};
        uint32_t size = sizeof(assigned);
        assert(!call(__NR_getsockname, duplicate, (uintptr_t)&assigned, (uintptr_t)&size, 0, 0));
        assert(assigned.nl_pid && assigned.nl_pid != 42);
        task_netlink_release(&files[duplicate]); files[duplicate] = (struct task_file){0};
        task_netlink_release(&files[initial]); files[initial] = (struct task_file){0};
        current.nsproxy->net_ns = NULL;
        initial = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        assert(initial >= 0);
        assert(!call(__NR_bind, initial, (uintptr_t)&automatic, sizeof(automatic), 0, 0));
        size = sizeof(assigned);
        assert(!call(__NR_getsockname, initial, (uintptr_t)&assigned, (uintptr_t)&size, 0, 0));
        assert(assigned.nl_pid == 42);
        assert(refcount_read(&scope->ns.count) == 2);
        put_net(scope); /* The moved socket now owns the last reference. */
        task_netlink_release(&files[isolated]); files[isolated] = (struct task_file){0};
        task_netlink_release(&files[initial]); files[initial] = (struct task_file){0};
        namespaces.net_ns = NULL;
        current = (struct task_struct){.nsproxy = &namespaces};
        net_namespace_reap();
        assert(!allocations);
    }
    puts("PASS netlink namespace ports: explicit, automatic, moved FD and retained identity");
}

/** @brief Keep processed udev unicast and multicast in the sender socket's scope. */
static void check_netlink_namespace_delivery(void)
{
    struct net *first, *second;
    assert(!IS_ERR(first = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!IS_ERR(second = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    current.pid = 651;
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    const struct sockaddr_nl sender_address = {.nl_family = AF_NETLINK, .nl_pid = 42, .nl_groups = 2};
    const struct sockaddr_nl receiver_address = {.nl_family = AF_NETLINK, .nl_pid = 77, .nl_groups = 2};
    const struct sockaddr_nl multicast = {.nl_family = AF_NETLINK, .nl_groups = 2};
    const struct sockaddr_nl unicast = {.nl_family = AF_NETLINK, .nl_pid = 77};
    const struct sockaddr_nl absent = {.nl_family = AF_NETLINK, .nl_pid = 78};
    current.nsproxy->net_ns = first;
    int sender = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT, 0, 0);
    int receiver = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT, 0, 0);
    assert(sender >= 0 && receiver >= 0);
    assert(!call(__NR_bind, sender, (uintptr_t)&sender_address, sizeof(sender_address), 0, 0));
    assert(!call(__NR_bind, receiver, (uintptr_t)&receiver_address, sizeof(receiver_address), 0, 0));
    current.nsproxy->net_ns = second;
    int other_sender = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT, 0, 0);
    int other_receiver = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT, 0, 0);
    assert(other_sender >= 0 && other_receiver >= 0);
    assert(!call(__NR_bind, other_sender, (uintptr_t)&sender_address, sizeof(sender_address), 0, 0));
    assert(!call(__NR_bind, other_receiver, (uintptr_t)&receiver_address, sizeof(receiver_address), 0, 0));
    const char payload[] = "scoped-device";
    char output[64];
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&multicast, sizeof(multicast)) == sizeof(payload));
    assert(receive(receiver, output, sizeof(output)) == sizeof(payload));
    assert(!memcmp(output, payload, sizeof(payload)));
    assert(receive(sender, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(other_sender, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(other_receiver, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&unicast, sizeof(unicast)) == sizeof(payload));
    assert(receive(receiver, output, sizeof(output)) == sizeof(payload));
    assert(receive(other_receiver, output, sizeof(output)) == -LINUX_EAGAIN);
    task_netlink_release(&files[receiver]); files[receiver] = (struct task_file){0};
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&unicast, sizeof(unicast)) == -LINUX_ECONNREFUSED);
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&absent, sizeof(absent)) == -LINUX_ECONNREFUSED);
    current.nsproxy->net_ns = NULL;
    for (int fd = 0; fd < 4; ++fd) {
        task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    }
    assert(refcount_read(&first->ns.count) == 1 && refcount_read(&second->ns.count) == 1);
    put_net(first); put_net(second);
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    net_namespace_reap();
    assert(!allocations);
    puts("PASS netlink namespace delivery: same-port unicast, multicast and moved sender FD");
}

/** @brief Preserve the 32-bit address flags consumed by systemd-resolved. */
static void check_ipv4_address_flags(void)
{
    struct netlink_message *message=calloc(1,sizeof(*message)+NL_MESSAGE_MAX);
    assert(message);
    struct nl_builder builder={.message=message};
    const struct nl_link_state link={.index=1,.address=0x7f000001,
        .mask=0xff000000,.name="lo"};
    assert(!nl_address4(&builder,1,&link,RTM_NEWADDR,true));
    const struct nlmsghdr *header=(const void *)message->data;
    uint32_t position=NLMSG_ALIGN(sizeof(*header)+sizeof(struct ifaddrmsg));
    bool found=false;
    while(position+sizeof(struct rtattr)<=header->nlmsg_len) {
        const struct rtattr *attribute=(const void *)(message->data+position);
        assert(attribute->rta_len>=sizeof(*attribute));
        if(attribute->rta_type==IFA_FLAGS) {
            uint32_t flags;
            assert(attribute->rta_len==sizeof(*attribute)+sizeof(flags));
            memcpy(&flags,attribute+1,sizeof(flags));
            assert(flags==IFA_F_PERMANENT);
            found=true;
        }
        position+=RTA_ALIGN(attribute->rta_len);
    }
    free(message);
    assert(found);
    puts("PASS IPv4 address flags: 32-bit IFA_FLAGS for resolved initialization");
}

/** @brief Scope route events and global device events to their actual owners. */
static void check_netlink_namespace_events(void)
{
    struct user_namespace *owner;
    struct net *root_owned, *user_owned;
    assert(!user_namespace_create(&current, &owner));
    assert(!IS_ERR(root_owned = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!IS_ERR(user_owned = copy_net_ns(CLONE_NEWNET, owner, NULL)));
    put_user_ns(owner);
    struct net *scopes[] = {NULL, root_owned, user_owned};
    int subscribers[3];
    const struct sockaddr_nl kernel_group = {.nl_family = AF_NETLINK, .nl_groups = 1};
    for (unsigned i = 0; i < 3; ++i) {
        current.nsproxy->net_ns = scopes[i];
        subscribers[i] = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT, 0, 0);
        assert(subscribers[i] >= 0);
        assert(!call(__NR_bind, subscribers[i], (uintptr_t)&kernel_group, sizeof(kernel_group), 0, 0));
    }
    char output[512];
    netlink_uevent_change("/devices/test", "test", "STATE=ready\0", sizeof("STATE=ready\0") - 1);
    assert(receive(subscribers[0], output, sizeof(output)) > 0);
    assert(receive(subscribers[1], output, sizeof(output)) > 0);
    assert(receive(subscribers[2], output, sizeof(output)) == -LINUX_EAGAIN);
    netlink_uevent_device("add", "/devices/test", "block", "SYNTH_UUID=0\0", sizeof("SYNTH_UUID=0\0") - 1);
    static const char device_event[] = "add@/devices/test\0ACTION=add\0DEVPATH=/devices/test\0"
        "SUBSYSTEM=block\0SYNTH_UUID=0\0SEQNUM=";
    for (unsigned i = 0; i < 3; ++i) {
        int count = receive(subscribers[i], output, sizeof(output));
        if (i == 2) assert(count == -LINUX_EAGAIN);
        else assert(count > (int)sizeof(device_event) && !memcmp(output, device_event, sizeof(device_event) - 1));
    }
    for(unsigned scope=0;scope<3;++scope) {
        net_interface_uevent(scopes[scope],NET_IF_LOOPBACK,"add","01234567-89ab-cdef-0123-456789abcdef");
        for(unsigned i=0;i<3;++i) {
            struct sockaddr_nl source={0};uint32_t source_length=sizeof(source);
            struct ucred credentials={0};
            int count=task_netlink_recv_staged(&files[subscribers[i]],output,sizeof(output),
                MSG_DONTWAIT,&source,&source_length,&credentials);
            if(i!=scope){assert(count==-LINUX_EAGAIN);continue;}
            assert(count>0 && source.nl_pid==0 && source.nl_groups==1);
            assert(!credentials.pid && !credentials.uid && !credentials.gid);
            static const char expected[]="add@/devices/virtual/net/lo\0ACTION=add\0"
                "DEVPATH=/devices/virtual/net/lo\0SUBSYSTEM=net\0INTERFACE=lo\0IFINDEX=1\0"
                "SYNTH_UUID=01234567-89ab-cdef-0123-456789abcdef\0SEQNUM=";
            assert(count>(int)sizeof(expected) && !memcmp(output,expected,sizeof(expected)-1));
        }
    }
    allocation_fail_after=0;
    net_interface_uevent(user_owned,NET_IF_LOOPBACK,"remove",NULL);
    allocation_fail_after=-1;
    assert(receive(subscribers[0],output,sizeof(output))==-LINUX_EAGAIN);
    assert(receive(subscribers[1],output,sizeof(output))==-LINUX_EAGAIN);
    assert(receive(subscribers[2],output,sizeof(output))==-LINUX_ENOBUFS);
    for (unsigned i = 0; i < 3; ++i) {
        task_netlink_release(&files[subscribers[i]]);
        files[subscribers[i]] = (struct task_file){0};
    }
    const struct sockaddr_nl route_group = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_IPV6_IFADDR};
    for (unsigned i = 0; i < 3; ++i) {
        current.nsproxy->net_ns = scopes[i];
        subscribers[i] = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
        assert(subscribers[i] >= 0);
        assert(!call(__NR_bind, subscribers[i], (uintptr_t)&route_group, sizeof(route_group), 0, 0));
    }
    additional_address = true;
    netlink_ipv6_changed(NULL);
    assert(receive(subscribers[0], output, sizeof(output)) > 0);
    assert(receive(subscribers[1], output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(subscribers[2], output, sizeof(output)) == -LINUX_EAGAIN);
    allocation_fail_after = 0;
    netlink_ipv6_changed(NULL);
    allocation_fail_after = -1;
    assert(receive(subscribers[0], output, sizeof(output)) == -LINUX_ENOBUFS);
    assert(receive(subscribers[1], output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(subscribers[2], output, sizeof(output)) == -LINUX_EAGAIN);
    current.nsproxy->net_ns = NULL;
    for (unsigned i = 0; i < 3; ++i) {
        task_netlink_release(&files[subscribers[i]]);
        files[subscribers[i]] = (struct task_file){0};
    }
    assert(refcount_read(&root_owned->ns.count) == 1 && refcount_read(&user_owned->ns.count) == 1);
    put_net(root_owned); put_net(user_owned);
    additional_address = false;
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    net_namespace_reap();
    assert(!allocations);
    puts("PASS netlink namespace events: route notifications, overruns and device-event user owner");
}

/** @brief Balance namespace references on socket allocation and FD-table failures. */
static void check_netlink_namespace_failures(void)
{
    struct net *scope;
    assert(!IS_ERR(scope = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    current.nsproxy->net_ns = scope;
    allocation_fail_after = 0;
    assert(call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0) == -LINUX_ENOMEM);
    allocation_fail_after = -1;
    assert(refcount_read(&scope->ns.count) == 1);
    for (unsigned i = 0; i < 4; ++i)
        assert(call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0) == i);
    assert(refcount_read(&scope->ns.count) == 5);
    assert(call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0) == -LINUX_EMFILE);
    assert(refcount_read(&scope->ns.count) == 5);
    current.nsproxy->net_ns = NULL;
    put_net(scope);
    for (unsigned i = 0; i < 4; ++i) {
        task_netlink_release(&files[i]); files[i] = (struct task_file){0};
    }
    net_namespace_reap();
    assert(!allocations);
    puts("PASS netlink namespace cleanup: ENOMEM, EMFILE and final socket release");
}

/** @brief Buffer options must control independent per-socket send/receive limits. */
static void check_netlink_buffers(void)
{
    const int protocols[] = {NETLINK_ROUTE, NETLINK_KOBJECT_UEVENT};
    for (unsigned protocol = 0; protocol < 2; ++protocol) {
        int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[protocol], 0, 0);
        int other = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[protocol], 0, 0);
        assert(fd >= 0 && other >= 0);
        const unsigned options[] = {7, 8};
        for (unsigned i = 0; i < 2; ++i) {
            int32_t value = -1;
            uint32_t size = sizeof(value);
            long result = call(__NR_getsockopt, fd, SOL_SOCKET, options[i],
                               (uintptr_t)&value, (uintptr_t)&size);
            if (result)
                fprintf(stderr, "FAIL netlink buffer option=%u get returned %ld, expected 0\n",
                        options[i], result);
            assert(result == 0 && value == 65536 && size == sizeof(value));
            const int32_t requests[] = {0, 8192, 65536, 65537, -1};
            const int32_t expected[] = {i ? 2304 : 4608, 16384, 131072, 131072, 131072};
            for (unsigned j = 0; j < 5; ++j) {
                value = requests[j];
                assert(!call(__NR_setsockopt, fd, SOL_SOCKET, options[i],
                             (uintptr_t)&value, sizeof(value)));
                assert(!call(__NR_getsockopt, fd, SOL_SOCKET, options[i],
                             (uintptr_t)&value, (uintptr_t)&size));
                assert(value == expected[j]);
            }
            value = 8192;
            assert(call(__NR_setsockopt, fd, SOL_SOCKET, options[i], (uintptr_t)&value, 3) == -LINUX_EINVAL);
            assert(call(__NR_setsockopt, fd, SOL_SOCKET, options[i], (uintptr_t)&value, UINT32_MAX) == -LINUX_EINVAL);
            assert(call(__NR_setsockopt, fd, SOL_SOCKET, options[i], 0, sizeof(value)) == -LINUX_EFAULT);
            assert(!call(__NR_getsockopt, fd, SOL_SOCKET, options[i], (uintptr_t)&value, (uintptr_t)&size));
            assert(value == 131072);
            size = UINT32_MAX;
            assert(call(__NR_getsockopt, fd, SOL_SOCKET, options[i], (uintptr_t)&value, (uintptr_t)&size) == -LINUX_EINVAL);
            size = sizeof(value);
            assert(call(__NR_getsockopt, fd, SOL_SOCKET, options[i], 0, (uintptr_t)&size) == -LINUX_EFAULT);
            assert(call(__NR_getsockopt, fd, SOL_SOCKET, options[i], (uintptr_t)&value, 0) == -LINUX_EFAULT);
            assert(!call(__NR_getsockopt, other, SOL_SOCKET, options[i], (uintptr_t)&value, (uintptr_t)&size));
            assert(value == 65536);
        }
        int32_t value = 0;
        uint32_t size = sizeof(value);
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 7, (uintptr_t)&value, sizeof(value)));
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, 8, (uintptr_t)&value, (uintptr_t)&size));
        assert(value == 131072);
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, 7, (uintptr_t)&value, (uintptr_t)&size));
        assert(value == 4608);
        task_netlink_release(&files[other]); files[other] = (struct task_file){0};
        task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    }
    net_namespace_reap();
    assert(!allocations);
}

/** @brief Enforce slot reservations and send limits through real route requests. */
static void check_netlink_buffer_limits(void)
{
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(fd >= 0);
    int32_t value = 8192;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 8, (uintptr_t)&value, sizeof(value)));
    struct nlmsghdr request = {.nlmsg_len = sizeof(request), .nlmsg_type = 0xffff,
                              .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 800};
    unsigned char output[8192];
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(send_req(fd, &request, sizeof(request)) == -LINUX_ENOBUFS);
    assert(receive(fd, output, sizeof(output)) > 0);
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    /* Shrinking below one slot preserves queued datagrams and denies new ones. */
    value = 0;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 8, (uintptr_t)&value, sizeof(value)));
    assert(send_req(fd, &request, sizeof(request)) == -LINUX_ENOBUFS);
    assert(receive(fd, output, sizeof(output)) > 0);
    assert(receive(fd, output, sizeof(output)) > 0);
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(send_req(fd, &request, sizeof(request)) == -LINUX_ENOBUFS);
    value = 8192;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 8, (uintptr_t)&value, sizeof(value)));
    struct { struct nlmsghdr h; struct ifinfomsg m; } dump = {
        .h = {.nlmsg_len = sizeof(dump), .nlmsg_type = RTM_GETLINK,
              .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP, .nlmsg_seq = 801},
        .m = {.ifi_family = AF_UNSPEC},
    };
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    assert(send_req(fd, &dump, sizeof(dump)) == -LINUX_ENOBUFS);
    assert(receive(fd, output, sizeof(output)) > 0);
    assert(send_req(fd, &dump, sizeof(dump)) == sizeof(dump));
    assert(send_req(fd, &request, sizeof(request)) == -LINUX_ENOBUFS);
    assert(receive_dump(fd, output, sizeof(output)) > 0);
    value = 4096;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 8, (uintptr_t)&value, sizeof(value)));
    assert(send_req(fd, &dump, sizeof(dump)) == -LINUX_ENOBUFS);
    value = 8192;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 8, (uintptr_t)&value, sizeof(value)));
    value = 0;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 7, (uintptr_t)&value, sizeof(value)));
    unsigned char payload[8196] = {0};
    struct nlmsghdr large = request;
    large.nlmsg_len = 4576;
    memcpy(payload, &large, sizeof(large));
    assert(send_req(fd, payload, 4577) == -LINUX_EMSGSIZE);
    assert(send_req(fd, payload, 4576) == 4576);
    assert(receive(fd, output, sizeof(output)) > 0);
    value = 65536;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, 7, (uintptr_t)&value, sizeof(value)));
    assert(send_req(fd, payload, 8196) == -LINUX_EMSGSIZE);
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    net_namespace_reap();
    assert(!allocations);
    puts("PASS netlink buffer limits: doubling/clamp/minimum, independent options, queue shrink/drain, dump reservation and send boundary");
}

/** @brief Verify SO_REUSEADDR state without changing netlink port exclusivity. */
static void check_netlink_reuseaddr(void)
{
    const int protocols[] = {NETLINK_ROUTE, NETLINK_KOBJECT_UEVENT};
    for (unsigned i = 0; i < sizeof(protocols) / sizeof(protocols[0]); ++i) {
        int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        int other = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        assert(fd >= 0 && other >= 0 && fd != other);
        int32_t value = -1;
        uint32_t size = sizeof(value);
        const uintptr_t data = (uintptr_t)&value, length = (uintptr_t)&size;
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_REUSEADDR, data, length) && value == 0);
        value = -7;
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR, data, sizeof(value)));
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR, 0, sizeof(value)) == -LINUX_EFAULT);
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR, data, sizeof(value) - 1) == -LINUX_EINVAL);
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR, data, UINT32_MAX) == -LINUX_EINVAL);
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_REUSEADDR, data, length) && value == 1);
        assert(size == sizeof(value));
        assert(!call(__NR_getsockopt, other, SOL_SOCKET, SO_REUSEADDR, data, length) && value == 0);
        value = 1;
        assert(!call(__NR_setsockopt, other, SOL_SOCKET, SO_REUSEADDR, data, sizeof(value)));
        struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_pid = 42, .nl_groups = i != 0};
        assert(!call(__NR_bind, fd, (uintptr_t)&addr, sizeof(addr), 0, 0));
        assert(call(__NR_bind, other, (uintptr_t)&addr, sizeof(addr), 0, 0) == -LINUX_EADDRINUSE);
        value = 0;
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR, data, sizeof(value)));
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_REUSEADDR, data, length) && value == 0);
        task_netlink_release(&files[other]); files[other] = (struct task_file){0};
        task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    }
    net_namespace_reap();
    assert(!allocations);
    puts("PASS route and kobject netlink SO_REUSEADDR: state and exclusive port binding");
}

/** @brief Admit official network services' route groups and a second bitmap word. */
static void check_network_service_groups(void)
{
    unsigned baseline = allocations;
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(fd >= 0);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1361};
    assert(!call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0));
    const uint32_t subscriptions[] = {3, 4, 8, 19, 32, 36};
    uint64_t expected = address.nl_groups;
    for (unsigned i = 0; i < sizeof(subscriptions) / sizeof(subscriptions[0]); ++i) {
        uint32_t group = subscriptions[i];
        assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                     (uintptr_t)&group, sizeof(group)));
        expected |= 1ULL << (group - 1);
    }
    uint32_t invalid = 37;
    assert(call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                (uintptr_t)&invalid, sizeof(invalid)) == -LINUX_EINVAL);
    uint64_t groups = 0;
    uint32_t size = sizeof(groups);
    assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                 (uintptr_t)&groups, (uintptr_t)&size));
    assert(size == sizeof(groups) && groups == expected);
    size = sizeof(address);
    assert(!call(__NR_getsockname, fd, (uintptr_t)&address, (uintptr_t)&size, 0, 0));
    assert(address.nl_groups == (uint32_t)expected);
    uint32_t high = 36;
    assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP,
                 (uintptr_t)&high, sizeof(high)));
    size = sizeof(groups);
    assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                 (uintptr_t)&groups, (uintptr_t)&size));
    assert(groups == (uint32_t)expected);
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    net_namespace_reap();
    assert(!nl_snapshots && allocations == baseline);
    puts("PASS official network service route groups and 64-bit membership query");
}

/** @brief Verify packet-info state and multicast membership query boundaries. */
static void check_netlink_metadata_options(void)
{
    const unsigned baseline = allocations;
    const int protocols[] = {NETLINK_ROUTE, NETLINK_KOBJECT_UEVENT};
    for (unsigned i = 0; i < sizeof(protocols) / sizeof(protocols[0]); ++i) {
        int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        int other = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, protocols[i], 0, 0);
        assert(fd >= 0 && other >= 0);
        int32_t value = -1;
        uint32_t size = sizeof(value);
        assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO,
                     (uintptr_t)&value, (uintptr_t)&size) && !value && size == sizeof(value));
        value = -7;
        assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO,
                     (uintptr_t)&value, sizeof(value)));
        assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO,
                     (uintptr_t)&value, (uintptr_t)&size) && value == 1);
        assert(!call(__NR_getsockopt, other, SOL_NETLINK, NETLINK_PKTINFO,
                     (uintptr_t)&value, (uintptr_t)&size) && !value);
        assert(call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO, 0, sizeof(value)) == -LINUX_EFAULT);
        assert(call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO, 0, UINT32_MAX) == -LINUX_EINVAL);
        size = sizeof(value) - 1;
        assert(call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO,
                    (uintptr_t)&value, (uintptr_t)&size) == -LINUX_EINVAL);
        assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO, 0, 1));
        size = sizeof(value);
        assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_PKTINFO,
                     (uintptr_t)&value, (uintptr_t)&size) && !value);

        uint32_t groups[2] = {UINT32_MAX, UINT32_MAX};
        size = sizeof(groups);
        assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                     (uintptr_t)groups, (uintptr_t)&size) && !size && groups[0] == UINT32_MAX);
        uint32_t group = i ? 2 : 1;
        uint32_t bitmap_size = i ? sizeof(uint32_t) : sizeof(groups);
        assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                     (uintptr_t)&group, sizeof(group)));
        for (unsigned capacity = 0; capacity <= sizeof(groups); ++capacity) {
            groups[0] = groups[1] = UINT32_MAX;
            size = capacity;
            assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                         (uintptr_t)groups, (uintptr_t)&size) && size == bitmap_size);
            assert(groups[0] == (capacity >= sizeof(uint32_t) ? 1u << (group - 1) : UINT32_MAX));
            assert(groups[1] == (!i && capacity == sizeof(groups) ? 0 : UINT32_MAX));
        }
        size = 0;
        assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                     0, (uintptr_t)&size) && size == bitmap_size);
        size = sizeof(groups);
        assert(call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                    0, (uintptr_t)&size) == -LINUX_EFAULT);
        assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP,
                     (uintptr_t)&group, sizeof(group)));
        size = sizeof(groups);
        assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                     (uintptr_t)groups, (uintptr_t)&size) && size == bitmap_size && !groups[0]);
        size = UINT32_MAX;
        assert(call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                    (uintptr_t)groups, (uintptr_t)&size) == -LINUX_EINVAL);
        task_netlink_release(&files[other]); files[other] = (struct task_file){0};
        task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    }
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS netlink metadata options: per-OFD state, short buffers and membership lifecycle");
}

/** @brief Verify privileged uevents, sender metadata and burst queue capacity. */
static void check_uevent_userspace_delivery(void)
{
    int sender = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT, 0, 0);
    int kernel = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT, 0, 0);
    int monitor = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT, 0, 0);
    int worker = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT, 0, 0);
    assert(sender >= 0 && kernel >= 0 && monitor >= 0 && worker >= 0);

    current.pid = 651;
    current.tgid = 650;
    current.uid = 1000;
    current.gid = 1001;
    current.cap_effective = 0;
    const struct sockaddr_nl sender_address = {.nl_family = AF_NETLINK, .nl_pid = 42, .nl_groups = 2};
    const struct sockaddr_nl kernel_address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    const struct sockaddr_nl udev_address = {.nl_family = AF_NETLINK, .nl_groups = 2};
    const struct sockaddr_nl worker_address = {.nl_family = AF_NETLINK, .nl_pid = 77};
    const struct sockaddr_nl unknown_address = {.nl_family = AF_NETLINK, .nl_pid = 78};
    const struct sockaddr_nl no_target = {.nl_family = AF_NETLINK};
    assert(!call(__NR_bind, monitor, (uintptr_t)&udev_address, sizeof(udev_address), 0, 0));
    assert(!call(__NR_bind, kernel, (uintptr_t)&kernel_address, sizeof(kernel_address), 0, 0));
    assert(!call(__NR_bind, sender, (uintptr_t)&sender_address, sizeof(sender_address), 0, 0));
    assert(!call(__NR_bind, worker, (uintptr_t)&worker_address, sizeof(worker_address), 0, 0));

    char output[64];
    int32_t capacity = 1024 * 1024;
    assert(call(__NR_setsockopt, kernel, SOL_SOCKET, SO_RCVBUFFORCE,
                (uintptr_t)&capacity, sizeof(capacity)) == -LINUX_EPERM);
    for (unsigned i = 0; i < 64; ++i)
        netlink_uevent_device("add", "/devices/coldplug", "block", "", 0);
    for (unsigned i = 0; i < 64; ++i)
        assert(receive(kernel, output, sizeof(output)) == sizeof(output));
    assert(!nl_socket(&files[kernel])->queued_bytes);
    assert(receive(kernel, output, sizeof(output)) == -LINUX_EAGAIN);

    const char payload[] = "processed-device";
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&udev_address, sizeof(udev_address)) == -LINUX_EPERM);
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&worker_address, sizeof(worker_address)) == -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    uint32_t capacity_size = sizeof(capacity);
    assert(!call(__NR_setsockopt, kernel, SOL_SOCKET, SO_RCVBUFFORCE,
                 (uintptr_t)&capacity, sizeof(capacity)));
    assert(!call(__NR_getsockopt, kernel, SOL_SOCKET, SO_RCVBUF,
                 (uintptr_t)&capacity, (uintptr_t)&capacity_size));
    assert(capacity == 2 * 1024 * 1024);
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&kernel_address, sizeof(kernel_address)) == -LINUX_EPERM);
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&no_target, sizeof(no_target)) == -LINUX_EPERM);
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&unknown_address, sizeof(unknown_address)) == -LINUX_ECONNREFUSED);
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&udev_address, sizeof(udev_address)) == sizeof(payload));
    current.uid = 2000;
    current.gid = 2001;
    assert(receive(kernel, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(sender, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(worker, output, sizeof(output)) == -LINUX_EAGAIN);

    struct sockaddr_nl from = {0};
    struct ucred credentials = {0};
    uint32_t from_size = 0;
    assert(task_netlink_recv_staged(&files[monitor], output, sizeof(output), MSG_PEEK,
                                    &from, &from_size, &credentials) == sizeof(payload));
    assert(from_size == sizeof(from) && from.nl_family == AF_NETLINK &&
           from.nl_pid == sender_address.nl_pid && from.nl_groups == 2);
    assert(credentials.pid == 650 && credentials.uid == 1000 && credentials.gid == 1001);
    assert(receive(monitor, output, sizeof(output)) == sizeof(payload));
    assert(!memcmp(output, payload, sizeof(payload)));
    assert(receive(monitor, output, sizeof(output)) == -LINUX_EAGAIN);

    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&worker_address, sizeof(worker_address)) == sizeof(payload));
    assert(task_netlink_recv_staged(&files[worker], output, sizeof(output), MSG_DONTWAIT,
                                    &from, &from_size, &credentials) == sizeof(payload));
    assert(from.nl_pid == sender_address.nl_pid && !from.nl_groups);
    assert(credentials.pid == 650 && credentials.uid == 2000 && credentials.gid == 2001);
    assert(!memcmp(output, payload, sizeof(payload)));
    assert(receive(monitor, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(kernel, output, sizeof(output)) == -LINUX_EAGAIN);

    const uint32_t userspace_group = 2;
    assert(!call(__NR_setsockopt, monitor, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP,
                 (uintptr_t)&userspace_group, sizeof(userspace_group)));
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&udev_address, sizeof(udev_address)) == sizeof(payload));
    assert(receive(monitor, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(!call(__NR_setsockopt, monitor, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                 (uintptr_t)&userspace_group, sizeof(userspace_group)));
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&udev_address, sizeof(udev_address)) == sizeof(payload));
    assert(receive(monitor, output, sizeof(output)) == sizeof(payload));

    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, sizeof(payload), NULL, NULL, true);
    assert(task_netlink_recv_staged(&files[kernel], output, sizeof(output), MSG_DONTWAIT,
                                    &from, &from_size, &credentials) == sizeof(payload));
    assert(!from.nl_pid && from.nl_groups == 1 &&
           !credentials.pid && !credentials.uid && !credentials.gid);
    assert(receive(monitor, output, sizeof(output)) == -LINUX_EAGAIN);

    allocation_fail_after = 1; /* The snapshot succeeds but the unicast queue allocation fails. */
    assert(task_netlink_send(&files[sender], payload, sizeof(payload), 0,
                            (uintptr_t)&worker_address, sizeof(worker_address)) == -LINUX_ENOBUFS);
    allocation_fail_after = -1;
    assert(receive(worker, output, sizeof(output)) == -LINUX_EAGAIN);
    for (int fd = 0; fd < 4; ++fd) {
        task_netlink_release(&files[fd]);
        files[fd] = (struct task_file){0};
    }
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    net_namespace_reap();
    assert(!allocations);
    puts("PASS kobject uevent: coldplug bursts, receive budgets, group isolation and sender metadata");
}

/** @brief Exercise filter installation and message delivery on both netlink protocols. */
static void check_netlink_filter(void)
{
    int monitor = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT, 0, 0);
    int route = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(monitor >= 0 && route >= 0);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 1};
    assert(!call(__NR_bind, monitor, (uintptr_t)&address, sizeof(address), 0, 0));

    struct sock_filter match[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 4),
        BPF_STMT(BPF_ALU | BPF_AND | BPF_K, 0xffff0000),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x12340000, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, 9),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog program = {.len = sizeof(match) / sizeof(match[0]), .filter = match};
    uintptr_t data = (uintptr_t)&program;
    int value = 0;
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, data, sizeof(program) - 1) == -LINUX_EINVAL);
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, 0, sizeof(program)) == -LINUX_EFAULT);
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_DETACH_FILTER, (uintptr_t)&value, 0) == -LINUX_EINVAL);
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_DETACH_FILTER, 0, sizeof(value)) == -LINUX_EFAULT);
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_DETACH_FILTER, (uintptr_t)&value, sizeof(value)) == -LINUX_ENOENT);
    assert(!call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, data, sizeof(program)));

    uint8_t payload[] = {0, 0, 0, 0, 0x12, 0x34, 0x56, 0x78, 0xaa, 0xbb, 0xcc, 0xdd};
    uint8_t output[64];
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, sizeof(payload), NULL, NULL, true);
    assert(receive(monitor, output, sizeof(output)) == 9);
    assert(!memcmp(output, payload, 9));
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, 7, NULL, NULL, true);
    assert(receive(monitor, output, sizeof(output)) == -LINUX_EAGAIN);
    payload[4] = 0x21;
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, sizeof(payload), NULL, NULL, true);
    assert(receive(monitor, output, sizeof(output)) == -LINUX_EAGAIN);
    payload[4] = 0x12;

    struct sock_filter arithmetic[] = {
        BPF_STMT(BPF_LDX | BPF_W | BPF_IMM, 1),
        BPF_STMT(BPF_LD | BPF_H | BPF_IND, 3),
        BPF_STMT(BPF_ALU | BPF_AND | BPF_K, 15),
        BPF_STMT(BPF_ST, 0),
        BPF_STMT(BPF_LD | BPF_W | BPF_LEN, 0),
        BPF_STMT(BPF_LDX | BPF_MEM, 0),
        BPF_STMT(BPF_ALU | BPF_SUB | BPF_X, 0),
        BPF_STMT(BPF_ALU | BPF_ADD | BPF_K, 1),
        BPF_STMT(BPF_RET | BPF_A, 0),
    };
    struct sock_fprog expression = {.len = sizeof(arithmetic) / sizeof(arithmetic[0]), .filter = arithmetic};
    assert(!call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&expression, sizeof(expression)));
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, sizeof(payload), NULL, NULL, true);
    assert(receive(monitor, output, sizeof(output)) == 9);
    struct sock_filter invalid_path[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_IMM, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 0),
        BPF_STMT(BPF_ST, 0),
        BPF_STMT(BPF_LD | BPF_MEM, 0),
        BPF_STMT(BPF_RET | BPF_A, 0),
    };
    struct sock_fprog bad_path = {.len = sizeof(invalid_path) / sizeof(invalid_path[0]), .filter = invalid_path};
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&bad_path, sizeof(bad_path)) == -LINUX_EINVAL);
    struct sock_filter bad_jump[] = {
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 3, 0),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog jump = {.len = 2, .filter = bad_jump};
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&jump, sizeof(jump)) == -LINUX_EINVAL);
    struct sock_filter divide[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_IMM, 1),
        BPF_STMT(BPF_LDX | BPF_W | BPF_IMM, 0),
        BPF_STMT(BPF_ALU | BPF_DIV | BPF_X, 0),
        BPF_STMT(BPF_RET | BPF_K, 9),
    };
    struct sock_fprog zero_divisor = {.len = 4, .filter = divide};
    assert(!call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&zero_divisor, sizeof(zero_divisor)));
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, sizeof(payload), NULL, NULL, true);
    assert(receive(monitor, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(!call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, data, sizeof(program)));

    struct sock_filter invalid[] = {BPF_STMT(BPF_LD | BPF_W | BPF_IMM, 0)};
    struct sock_fprog bad = {.len = 1, .filter = invalid};
    assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&bad, sizeof(bad)) == -LINUX_EINVAL);
    for (int fail = 0; fail < 2; ++fail) {
        allocation_fail_after = fail;
        assert(call(__NR_setsockopt, monitor, SOL_SOCKET, SO_ATTACH_FILTER, data, sizeof(program)) == -LINUX_ENOMEM);
        allocation_fail_after = -1;
    }
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, sizeof(payload), NULL, NULL, true);
    assert(receive(monitor, output, sizeof(output)) == 9);
    assert(!call(__NR_setsockopt, monitor, SOL_SOCKET, SO_DETACH_FILTER, (uintptr_t)&value, sizeof(value)));
    nl_multicast(NULL, NETLINK_KOBJECT_UEVENT, 1, payload, sizeof(payload), NULL, NULL, true);
    assert(receive(monitor, output, sizeof(output)) == (int)sizeof(payload));

    struct sock_filter reject[] = {BPF_STMT(BPF_RET | BPF_K, 0)};
    struct sock_filter truncate[] = {BPF_STMT(BPF_RET | BPF_K, 4)};
    struct sock_fprog route_filter = {.len = 1, .filter = reject};
    struct { struct nlmsghdr header; struct ifinfomsg info; } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETLINK,
                   .nlmsg_flags = NLM_F_REQUEST},
        .info = {.ifi_index = 1},
    };
    address = (struct sockaddr_nl){.nl_family = AF_NETLINK, .nl_groups = RTMGRP_IPV6_IFADDR};
    assert(!call(__NR_bind, route, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_setsockopt, route, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&route_filter, sizeof(route_filter)));
    additional_address = true;
    netlink_ipv6_changed(NULL);
    assert(receive(route, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(send_req(route, &request, sizeof(request)) == sizeof(request));
    assert(receive(route, output, sizeof(output)) == -LINUX_EAGAIN);
    request.header.nlmsg_flags |= NLM_F_DUMP;
    assert(send_req(route, &request, sizeof(request)) == sizeof(request));
    assert(receive(route, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(nl_socket(&files[route])->queued_bytes == 0);
    request.header.nlmsg_flags = NLM_F_REQUEST;
    route_filter.filter = truncate;
    assert(!call(__NR_setsockopt, route, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&route_filter, sizeof(route_filter)));
    additional_address = false;
    netlink_ipv6_changed(NULL);
    assert(receive(route, output, sizeof(output)) == 4);
    assert(send_req(route, &request, sizeof(request)) == sizeof(request));
    route_filter.filter = reject;
    assert(!call(__NR_setsockopt, route, SOL_SOCKET, SO_ATTACH_FILTER, (uintptr_t)&route_filter, sizeof(route_filter)));
    assert(receive(route, output, sizeof(output)) == 4);
    task_netlink_release(&files[route]); files[route] = (struct task_file){0};
    task_netlink_release(&files[monitor]); files[monitor] = (struct task_file){0};
    puts("PASS netlink socket filters: admission, multicast, unicast, rollback and release");
}

/** @brief Assert a route socket exports only its namespace's loopback. */
static void check_scoped_loopback(int fd, bool up)
{
    struct { struct nlmsghdr header; struct ifinfomsg link; } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETLINK,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP},
        .link = {.ifi_family = AF_UNSPEC},
    };
    assert(send_req(fd, &request, sizeof(request)) == sizeof(request));
    unsigned char output[8192];
    int count = receive_dump(fd, output, sizeof(output));
    unsigned links = 0;
    for (unsigned pos = 0; pos < (unsigned)count;) {
        struct nlmsghdr *header = (void *)(output + pos);
        assert(header->nlmsg_type == RTM_NEWLINK);
        struct ifinfomsg *link = (void *)(header + 1);
        assert(link->ifi_index == 1);
        assert(!!(link->ifi_flags & IFF_UP) == up);
        ++links;
        pos += NLMSG_ALIGN(header->nlmsg_len);
    }
    assert(links == 1);
}

/** @brief Keep interface dumps and mutations in a transferred socket's scope. */
static void check_netlink_interface_scopes(void)
{
    unsigned baseline = allocations;
    struct net *first, *second;
    assert(!IS_ERR(first = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!IS_ERR(second = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    current.nsproxy->net_ns = first;
    int first_fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(first_fd >= 0);
    current.nsproxy->net_ns = second;
    int second_fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(second_fd >= 0);
    check_scoped_loopback(first_fd, false);
    check_scoped_loopback(second_fd, false);
    struct { struct nlmsghdr header; struct ifinfomsg link; } change = {
        .header = {.nlmsg_len = sizeof(change), .nlmsg_type = RTM_NEWLINK,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK},
        .link = {.ifi_family = AF_UNSPEC, .ifi_index = 1,
                 .ifi_change = IFF_UP, .ifi_flags = IFF_UP},
    };
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    assert(send_req(first_fd, &change, sizeof(change)) == sizeof(change));
    unsigned char output[8192];
    assert(receive(first_fd, output, sizeof(output)) > 0);
    assert(((struct nlmsgerr *)((struct nlmsghdr *)(void *)output + 1))->error == 0);
    check_scoped_loopback(first_fd, true);
    check_scoped_loopback(second_fd, false);
    change.link.ifi_index = 2;
    assert(send_req(first_fd, &change, sizeof(change)) == sizeof(change));
    assert(receive(first_fd, output, sizeof(output)) > 0);
    assert(((struct nlmsgerr *)((struct nlmsghdr *)(void *)output + 1))->error == -LINUX_ENODEV);
    struct { struct nlmsghdr header; struct rtmsg route; } routes = {
        .header = {.nlmsg_len = sizeof(routes), .nlmsg_type = RTM_GETROUTE,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP},
        .route = {.rtm_family = AF_INET},
    };
    assert(send_req(second_fd, &routes, sizeof(routes)) == sizeof(routes));
    assert(receive(second_fd, output, sizeof(output)) == 20);
    assert(((struct nlmsghdr *)(void *)output)->nlmsg_type == NLMSG_DONE);
    assert(send_req(first_fd, &routes, sizeof(routes)) == sizeof(routes));
    int bytes = receive_dump(first_fd, output, sizeof(output));
    assert(bytes > 0);
    struct nlmsghdr *header = (void *)output;
    assert(header->nlmsg_type == RTM_NEWROUTE);
    assert(((struct rtmsg *)(header + 1))->rtm_dst_len == 8);
    assert(NLMSG_ALIGN(header->nlmsg_len) == (unsigned)bytes);
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    task_netlink_release(&files[first_fd]); files[first_fd] = (struct task_file){0};
    task_netlink_release(&files[second_fd]); files[second_fd] = (struct task_file){0};
    put_net(first); put_net(second);
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS network-scoped interface dumps, loopback state, IPv4 routes and moved netlink FD");
}

/** @brief Authorize mutations against the socket network's immutable user owner. */
static void check_netlink_interface_authority(void)
{
    unsigned baseline = allocations;
    struct user_namespace *owner, *other_owner;
    current.euid = 1000;
    assert(!user_namespace_create(&current, &owner));
    assert(!user_namespace_create(&current, &other_owner));
    struct net *owned, *other;
    assert(!IS_ERR(owned = copy_net_ns(CLONE_NEWNET, owner, NULL)));
    assert(!IS_ERR(other = copy_net_ns(CLONE_NEWNET, other_owner, NULL)));
    struct net *scopes[] = {owned, other, NULL};
    int sockets[3];
    for (unsigned i = 0; i < 3; ++i) {
        current.nsproxy->net_ns = scopes[i];
        sockets[i] = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
        assert(sockets[i] >= 0);
    }
    current.user_ns = owner;
    current.nsproxy->net_ns = other;
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    struct ifreq request = {.ifr_name = "lo", .data.flags = IFF_UP};
    assert(!task_netlink_ioctl(&files[sockets[0]], SIOCSIFFLAGS, (uintptr_t)&request));
    assert(task_netlink_ioctl(&files[sockets[1]], SIOCSIFFLAGS, (uintptr_t)&request) == -LINUX_EPERM);
    assert(task_netlink_ioctl(&files[sockets[2]], SIOCSIFFLAGS, (uintptr_t)&request) == -LINUX_EPERM);
    assert(!task_netlink_ioctl(&files[sockets[0]], SIOCGIFFLAGS, (uintptr_t)&request));
    assert(request.data.flags & IFF_UP);
    assert(!task_netlink_ioctl(&files[sockets[1]], SIOCGIFFLAGS, (uintptr_t)&request));
    assert(!(request.data.flags & IFF_UP));
    struct { struct nlmsghdr header; struct ifinfomsg link; } change = {
        .header = {.nlmsg_len = sizeof(change), .nlmsg_type = RTM_NEWLINK,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK},
        .link = {.ifi_index = 1, .ifi_change = IFF_UP},
    };
    unsigned char output[512];
    for (unsigned i = 0; i < 3; ++i) {
        assert(send_req(sockets[i], &change, sizeof(change)) == sizeof(change));
        assert(receive(sockets[i], output, sizeof(output)) > 0);
        assert(((struct nlmsghdr *)(void *)output)->nlmsg_type == NLMSG_ERROR);
        assert(((struct nlmsgerr *)((struct nlmsghdr *)(void *)output + 1))->error ==
               (i ? -LINUX_EPERM : 0));
    }
    current.cap_effective = 0;
    assert(task_netlink_ioctl(&files[sockets[0]], SIOCSIFFLAGS, (uintptr_t)&request) == -LINUX_EPERM);
    assert(send_req(sockets[0], &change, sizeof(change)) == sizeof(change));
    assert(receive(sockets[0], output, sizeof(output)) > 0);
    assert(((struct nlmsgerr *)((struct nlmsghdr *)(void *)output + 1))->error == -LINUX_EPERM);
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces, .euid = 2000, .cap_effective = 1ULL << CAP_NET_ADMIN};
    request.data.flags = IFF_UP;
    assert(!task_netlink_ioctl(&files[sockets[1]], SIOCSIFFLAGS, (uintptr_t)&request));
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    for (unsigned i = 0; i < 3; ++i) {
        task_netlink_release(&files[sockets[i]]);
        files[sockets[i]] = (struct task_file){0};
    }
    put_net(owned); put_net(other);
    put_user_ns(owner); put_user_ns(other_owner);
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS interface authority: creating scope, local and ancestor admin, cross-owner denial");
}

/** @brief Keep explicit IPv4 routes, allocation rollback and proc views scope-local. */
static void check_scoped_ipv4_routes(void)
{
    unsigned baseline = allocations;
    struct net *first, *second;
    assert(!IS_ERR(first = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!IS_ERR(second = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!net_interface_set_up(first, NET_IF_LOOPBACK, true));
    assert(!net_interface_set_up(second, NET_IF_LOOPBACK, true));
    struct net_ipv4_route route = {.destination = 0xc6336400u, .mask = 0xffffff00u,
        .ifindex = NET_IF_LOOPBACK, .metric = 10, .flags = RTF_UP};
    allocation_fail_after = 0;
    assert(net_ipv4_route_update(first, &route, false, false) == -LINUX_ENOMEM);
    allocation_fail_after = -1;
    assert(!first->ipv4_routes && !second->ipv4_routes);
    assert(!net_ipv4_route_update(first, &route, false, false));
    assert(net_ipv4_route_update(first, &route, false, false) == -LINUX_EEXIST);
    struct net_ipv4_path path;
    assert(!net_ipv4_route_lookup(first, 0xc6336401u, 0, 0, &path));
    assert(path.ifindex == NET_IF_LOOPBACK && path.source == 0x7f000001u);
    assert(net_ipv4_route_lookup(second, 0xc6336401u, 0, 0, &path) == -LINUX_ENETUNREACH);
    route.metric = 20;
    allocation_fail_after = 0;
    assert(!net_ipv4_route_update(first, &route, false, true));
    allocation_fail_after = -1;
    assert(first->ipv4_routes->route.metric == 20);
    char text[2048] = {0};
    struct text_stream stream = {.buffer = text, .capacity = sizeof(text) - 1};
    current.nsproxy->net_ns = first;
    assert(!net_proc_emit(&stream, "route") && strstr(text, "006433c6"));
    current.nsproxy->net_ns = second;
    memset(text, 0, sizeof(text));
    stream = (struct text_stream){.buffer = text, .capacity = sizeof(text) - 1};
    assert(!net_proc_emit(&stream, "route") && !strstr(text, "006433c6"));
    memset(text, 0, sizeof(text));
    stream = (struct text_stream){.buffer = text, .capacity = sizeof(text) - 1};
    assert(!net_proc_emit(&stream, "dev") && strstr(text, "lo:") && !strstr(text, "eth0"));
    const char *empty_leaves[] = {"if_inet6", "ipv6_route"};
    for (unsigned i = 0; i < sizeof(empty_leaves) / sizeof(empty_leaves[0]); ++i) {
        memset(text, 0, sizeof(text));
        stream = (struct text_stream){.buffer = text, .capacity = sizeof(text) - 1};
        assert(!net_proc_emit(&stream, empty_leaves[i]) && !stream.position);
    }
    assert(net_ipv4_route_update(second, &route, true, false) == -LINUX_ESRCH);
    assert(!net_ipv4_route_update(first, &route, true, false) && !first->ipv4_routes);
    assert(!net_ipv4_route_update(first, &route, false, false));
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    put_net(first); put_net(second);
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS scoped IPv4 routes and proc: isolation, OOM, replacement, removal and final cleanup");
}

/** @brief Isolate link baselines, failed capture, notifications and overrun recovery. */
static void check_scoped_link_events(void)
{
    unsigned baseline = allocations;
    struct net *first, *second;
    assert(!IS_ERR(first = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!IS_ERR(second = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    struct net *scopes[] = {NULL, first, second};
    int sockets[3];
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK};
    for (unsigned i = 0; i < 3; ++i) {
        current.nsproxy->net_ns = scopes[i];
        sockets[i] = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
        assert(sockets[i] >= 0);
        unsigned before = allocations;
        int capture_allocations = scopes[i] ? 2 : 5;
        for (int fail = 0; fail < capture_allocations; ++fail) {
            allocation_fail_after = fail;
            assert(call(__NR_bind, sockets[i], (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_ENOMEM);
            allocation_fail_after = -1;
            assert(!nl_socket(&files[sockets[i]])->bound && !nl_socket(&files[sockets[i]])->groups);
            assert(!nl_find_snapshot(scopes[i]) && allocations == before);
        }
        assert(!call(__NR_bind, sockets[i], (uintptr_t)&address, sizeof(address), 0, 0));
    }
    assert(!net_interface_set_up(first, NET_IF_LOOPBACK, true));
    netlink_network_changed(first);
    unsigned char output[512];
    assert(receive(sockets[1], output, sizeof(output)) > 0);
    struct nlmsghdr *header = (void *)output;
    assert(header->nlmsg_type == RTM_NEWLINK && ((struct ifinfomsg *)(header + 1))->ifi_flags & IFF_UP);
    assert(receive(sockets[0], output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(sockets[2], output, sizeof(output)) == -LINUX_EAGAIN);
    assert(!net_interface_set_up(first, NET_IF_LOOPBACK, false));
    allocation_fail_after = 0;
    netlink_network_changed(first);
    allocation_fail_after = -1;
    assert(receive(sockets[1], output, sizeof(output)) == -LINUX_ENOBUFS);
    assert(receive(sockets[0], output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(sockets[2], output, sizeof(output)) == -LINUX_EAGAIN);
    netlink_network_changed(first);
    assert(receive(sockets[1], output, sizeof(output)) > 0);
    header = (void *)output;
    assert(header->nlmsg_type == RTM_NEWLINK && !(((struct ifinfomsg *)(header + 1))->ifi_flags & IFF_UP));
    current.nsproxy->net_ns = first;
    int duplicate = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(duplicate >= 0);
    assert(!call(__NR_bind, duplicate, (uintptr_t)&address, sizeof(address), 0, 0));
    task_netlink_release(&files[sockets[1]]); files[sockets[1]] = (struct task_file){0};
    assert(nl_find_snapshot(first));
    int group = RTNLGRP_LINK;
    assert(!call(__NR_setsockopt, duplicate, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP,
                 (uintptr_t)&group, sizeof(group)));
    assert(!nl_find_snapshot(first) && nl_find_snapshot(second) && nl_find_snapshot(NULL));
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    task_netlink_release(&files[duplicate]); files[duplicate] = (struct task_file){0};
    for (unsigned i = 0; i < 3; i += 2) {
        task_netlink_release(&files[sockets[i]]); files[sockets[i]] = (struct task_file){0};
    }
    put_net(first); put_net(second);
    net_namespace_reap();
    assert(!nl_snapshots && allocations == baseline);
    puts("PASS scoped link events: capture rollback, delivery, overrun, retry and last subscriber");
}

/** @brief Validate one IPv4 notification's serialized value and source group. */
static void check_ipv4_event(int fd, uint16_t type, uint32_t expected, uint32_t index)
{
    unsigned char output[512];
    struct sockaddr_nl source;
    uint32_t size = sizeof(source);
    int bytes = task_netlink_recv(&files[fd], output, sizeof(output), MSG_DONTWAIT,
                                 (uintptr_t)&source, (uintptr_t)&size);
    const struct nlmsghdr *header = (const void *)output;
    assert(bytes > 0 && header->nlmsg_len == (uint32_t)bytes);
    assert(header->nlmsg_type == type && !header->nlmsg_flags && !header->nlmsg_seq);
    bool address = type == RTM_NEWADDR || type == RTM_DELADDR;
    uint32_t payload = address ? sizeof(struct ifaddrmsg) : sizeof(struct rtmsg);
    assert(!source.nl_pid && source.nl_groups == (address ? 0x10u : 0x40u));
    if (address) {
        const struct ifaddrmsg *message = (const void *)(header + 1);
        assert(message->ifa_family == AF_INET && message->ifa_index == index);
    } else {
        assert(((const struct rtmsg *)(header + 1))->rtm_family == AF_INET);
    }
    const struct rtattr *attrs[RTA_NH_ID + 1] = {0};
    assert(!nl_parse_attrs((const uint8_t *)(header + 1) + payload,
                          bytes - sizeof(*header) - payload, attrs, RTA_NH_ID + 1));
    uint32_t actual = 0;
    assert(!nl_copy_attr(attrs[address ? IFA_LOCAL : RTA_DST], &actual, sizeof(actual)));
    assert(__builtin_bswap32(actual) == expected);
    if (address) assert(attrs[IFA_LABEL]);
    else {
        assert(!nl_copy_attr(attrs[RTA_OIF], &actual, sizeof(actual)));
        assert(actual == index);
    }
}

/** @brief Keep IPv4 notifications scoped and preserve snapshots across capture OOM. */
static void check_scoped_ipv4_events(void)
{
    unsigned baseline = allocations;
    struct net *first, *second;
    assert(!IS_ERR(first = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!IS_ERR(second = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    assert(!net_interface_set_up(first, NET_IF_LOOPBACK, true));
    assert(!net_interface_set_up(second, NET_IF_LOOPBACK, true));
    struct net *scopes[] = {first, second, NULL};
    int sockets[3];
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = 0x50};
    for (unsigned i = 0; i < 3; ++i) {
        current.nsproxy->net_ns = scopes[i];
        sockets[i] = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
        assert(sockets[i] >= 0);
        assert(!call(__NR_bind, sockets[i], (uintptr_t)&address, sizeof(address), 0, 0));
    }
    current.nsproxy->net_ns = second;
    assert(!net_interface_configure_ipv4(first, 1, 0xc6336401u, 0xffffff00u, 0xc63364ffu));
    check_ipv4_event(sockets[0], RTM_DELADDR, 0x7f000001u, 1);
    check_ipv4_event(sockets[0], RTM_NEWADDR, 0xc6336401u, 1);
    check_ipv4_event(sockets[0], RTM_DELROUTE, 0x7f000000u, 1);
    check_ipv4_event(sockets[0], RTM_NEWROUTE, 0xc6336400u, 1);
    unsigned char output[512];
    for (unsigned i = 0; i < 3; ++i)
        assert(receive(sockets[i], output, sizeof(output)) == -LINUX_EAGAIN);
    struct net_ipv4_route route = {.destination = 0xcb007100u, .mask = 0xffffff00u,
        .ifindex = 1, .metric = 7, .flags = RTF_UP};
    assert(!net_ipv4_route_update(first, &route, false, false));
    netlink_network_changed(first);
    check_ipv4_event(sockets[0], RTM_NEWROUTE, route.destination, 1);
    route.metric = 8;
    assert(!net_ipv4_route_update(first, &route, false, true));
    netlink_network_changed(first);
    check_ipv4_event(sockets[0], RTM_DELROUTE, route.destination, 1);
    check_ipv4_event(sockets[0], RTM_NEWROUTE, route.destination, 1);
    for (int fail = 0; fail < 2; ++fail) {
        uint32_t next = 0xc6336402u + (uint32_t)fail;
        unsigned before = allocations;
        allocation_fail_after = fail;
        assert(!net_interface_configure_ipv4(first, 1, next, 0xffffff00u, 0xc63364ffu));
        allocation_fail_after = -1;
        assert(allocations == before);
        assert(receive(sockets[0], output, sizeof(output)) == -LINUX_ENOBUFS);
        for (unsigned i = 1; i < 3; ++i)
            assert(receive(sockets[i], output, sizeof(output)) == -LINUX_EAGAIN);
        netlink_network_changed(first);
        check_ipv4_event(sockets[0], RTM_DELADDR, next - 1, 1);
        check_ipv4_event(sockets[0], RTM_NEWADDR, next, 1);
        assert(receive(sockets[0], output, sizeof(output)) == -LINUX_EAGAIN);
    }
    assert(!net_interface_register(3));
    assert(!net_interface_configure_ipv4(NULL, 3, 0xc0000201u, 0xffffff00u, 0xc00002ffu));
    check_ipv4_event(sockets[2], RTM_NEWADDR, 0xc0000201u, 3);
    check_ipv4_event(sockets[2], RTM_NEWROUTE, 0xc0000200u, 3);
    net_interface_remove(3);
    netlink_network_changed(NULL);
    check_ipv4_event(sockets[2], RTM_DELADDR, 0xc0000201u, 3);
    check_ipv4_event(sockets[2], RTM_DELROUTE, 0xc0000200u, 3);
    for (unsigned i = 0; i < 3; ++i) {
        assert(receive(sockets[i], output, sizeof(output)) == -LINUX_EAGAIN);
        task_netlink_release(&files[sockets[i]]); files[sockets[i]] = (struct task_file){0};
    }
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    put_net(first); put_net(second);
    net_namespace_reap();
    assert(!nl_snapshots && allocations == baseline);
    puts("PASS IPv4 notifications: scope, address/route replacement, OOM retry and detached interface");
}

/* Check the actual serialized address in both dumps and multicast messages. */
static void check_ipv6_record(const void *buffer, unsigned bytes, uint16_t type,
                              const struct in6_addr *expected)
{
    const struct nlmsghdr *header = buffer;
    assert(bytes >= sizeof(*header) && header->nlmsg_type == type);
    assert(header->nlmsg_len == bytes);
    bool address = type == RTM_NEWADDR || type == RTM_DELADDR;
    unsigned payload = address ? sizeof(struct ifaddrmsg) : sizeof(struct rtmsg);
    assert(bytes >= sizeof(*header) + payload);
    if (address) {
        const struct ifaddrmsg *message = (const void *)(header + 1);
        assert(message->ifa_family == AF_INET6 && message->ifa_index == 1);
        assert(message->ifa_prefixlen == 64);
    } else {
        const struct rtmsg *message = (const void *)(header + 1);
        assert(message->rtm_family == AF_INET6 && message->rtm_dst_len == 64);
    }
    const struct rtattr *attrs[RTA_NH_ID + 1] = {0};
    assert(!nl_parse_attrs((const uint8_t *)(header + 1) + payload,
                          bytes - sizeof(*header) - payload, attrs, RTA_NH_ID + 1));
    struct in6_addr actual = {0};
    unsigned kind = address ? IFA_ADDRESS : RTA_DST;
    assert(attrs[kind] && !nl_copy_attr(attrs[kind], &actual, sizeof(actual)));
    assert(!memcmp(&actual, expected, sizeof(actual)));
}

static void check_ipv6_ack(int fd, const void *request, unsigned bytes, int error)
{
    unsigned char output[512];
    assert(send_req(fd, request, bytes) == (int)bytes);
    assert(receive(fd, output, sizeof(output)) >= (int)(sizeof(struct nlmsghdr) + sizeof(struct nlmsgerr)));
    const struct nlmsghdr *header = (const void *)output;
    assert(header->nlmsg_type == NLMSG_ERROR);
    if (((const struct nlmsgerr *)(header + 1))->error != error)
        fprintf(stderr, "netlink request %u returned %d, expected %d\n",
                ((const struct nlmsghdr *)request)->nlmsg_type,
                ((const struct nlmsgerr *)(header + 1))->error, error);
    assert(((const struct nlmsgerr *)(header + 1))->error == error);
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
}

static void check_ipv6_event(int *listeners, uint16_t type, const struct in6_addr *expected)
{
    unsigned char output[512];
    int bytes = receive(listeners[0], output, sizeof(output));
    assert(bytes > 0);
    check_ipv6_record(output, (unsigned)bytes, type, expected);
    assert(!((struct nlmsghdr *)(void *)output)->nlmsg_seq);
    for (unsigned i = 0; i < 3; ++i)
        assert(receive(listeners[i], output, sizeof(output)) == -LINUX_EAGAIN);
}

/** @brief Preserve IPv6 control scope across task moves with observable stub state. */
static void check_scoped_ipv6_control(void)
{
    unsigned baseline = allocations;
    struct user_namespace *owners[2];
    current.euid = 1000;
    for (unsigned i = 0; i < 2; ++i) {
        assert(!user_namespace_create(&current, &owners[i]));
        assert(!IS_ERR(scoped_ipv6[i].ns = copy_net_ns(CLONE_NEWNET, owners[i], NULL)));
        scoped_ipv6[i].address = (struct net_ipv6_address){
            .address.s6_addr = {0x20, 1, 0x0d, 0xb8, 0, i + 1},
            .ifindex = 1, .prefix_length = 64, .flags = NET_IPV6_ADDR_PERMANENT,
            .preferred_until = UINT64_MAX, .valid_until = UINT64_MAX};
        scoped_ipv6[i].route = (struct net_ipv6_route){
            .destination = scoped_ipv6[i].address.address,
            .ifindex = 1, .prefix_length = 64, .metric = 1024,
            .flags = RTF_UP, .valid_until = UINT64_MAX};
        scoped_ipv6[i].has_address = scoped_ipv6[i].has_route = true;
    }
    struct net *scopes[] = {scoped_ipv6[0].ns, scoped_ipv6[1].ns, NULL};
    int listeners[3];
    const struct sockaddr_nl subscription = {.nl_family = AF_NETLINK,
        .nl_groups = RTMGRP_IPV6_IFADDR | RTMGRP_IPV6_ROUTE};
    for (unsigned i = 0; i < 3; ++i) {
        current.nsproxy->net_ns = scopes[i];
        listeners[i] = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
        assert(listeners[i] >= 0);
        assert(!call(__NR_bind, listeners[i], (uintptr_t)&subscription, sizeof(subscription), 0, 0));
    }
    current.nsproxy->net_ns = scopes[0];
    int command = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(command >= 0);
    current.nsproxy->net_ns = scopes[1];
    current.user_ns = owners[0];
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    unsigned char output[2048];
    struct { struct nlmsghdr h; struct ifaddrmsg m; } addresses = {
        .h = {.nlmsg_len = sizeof(addresses), .nlmsg_type = RTM_GETADDR,
              .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP}, .m = {.ifa_family = AF_INET6}};
    struct { struct nlmsghdr h; struct rtmsg m; } routes = {
        .h = {.nlmsg_len = sizeof(routes), .nlmsg_type = RTM_GETROUTE,
              .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP}, .m = {.rtm_family = AF_INET6}};
    for (unsigned i = 0; i < 2; ++i) {
        assert(send_req(listeners[i], &addresses, sizeof(addresses)) == sizeof(addresses));
        int bytes = receive_dump(listeners[i], output, sizeof(output));
        check_ipv6_record(output, bytes, RTM_NEWADDR, &scoped_ipv6[i].address.address);
        assert(send_req(listeners[i], &routes, sizeof(routes)) == sizeof(routes));
        bytes = receive_dump(listeners[i], output, sizeof(output));
        check_ipv6_record(output, bytes, RTM_NEWROUTE, &scoped_ipv6[i].route.destination);
    }
    const char *leaves[] = {"if_inet6", "ipv6_route"};
    const char *markers[] = {"20010db8000100000000000000000000", "20010db8000200000000000000000000"};
    for (unsigned i = 0; i < 2; ++i) {
        current.nsproxy->net_ns = scopes[i];
        for (unsigned j = 0; j < 2; ++j) {
            char text[2048] = {0};
            struct text_stream stream = {.buffer = text, .capacity = sizeof(text) - 1};
            assert(!net_proc_emit(&stream, leaves[j]));
            assert(strstr(text, markers[i]) && !strstr(text, markers[1 - i]));
        }
    }
    current.nsproxy->net_ns = scopes[1];
    struct { struct nlmsghdr h; struct ifaddrmsg m; struct rtattr a; struct in6_addr ip; } address = {
        .h = {.nlmsg_len = sizeof(address), .nlmsg_type = RTM_DELADDR,
              .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK},
        .m = {.ifa_family = AF_INET6, .ifa_prefixlen = 64, .ifa_index = 1},
        .a = {.rta_len = 20, .rta_type = IFA_LOCAL}, .ip = scoped_ipv6[0].address.address};
    struct { struct nlmsghdr h; struct rtmsg m; struct rtattr dst; struct in6_addr ip;
             struct rtattr oif; uint32_t index; } route = {
        .h = {.nlmsg_len = sizeof(route), .nlmsg_type = RTM_DELROUTE,
              .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK},
        .m = {.rtm_family = AF_INET6, .rtm_dst_len = 64,
              .rtm_table = RT_TABLE_MAIN, .rtm_type = RTN_UNICAST},
        .dst = {.rta_len = 20, .rta_type = RTA_DST}, .ip = scoped_ipv6[0].route.destination,
        .oif = {.rta_len = 8, .rta_type = RTA_OIF}, .index = 1};
    /* The current task owns the first socket's network while living in its sibling. */
    for (unsigned i = 1; i < 3; ++i) {
        check_ipv6_ack(listeners[i], &address, sizeof(address), -LINUX_EPERM);
        check_ipv6_ack(listeners[i], &route, sizeof(route), -LINUX_EPERM);
    }
    struct in6_ifreq in6 = {.ifr6_addr = address.ip, .ifr6_prefixlen = 64, .ifr6_ifindex = 1};
    struct in6_rtmsg in6route = {.rtmsg_dst = route.ip, .rtmsg_dst_len = 64,
                               .rtmsg_ifindex = 1, .rtmsg_metric = 1024, .rtmsg_flags = RTF_UP};
    for (unsigned i = 1; i < 3; ++i) {
        assert(net_ipv6_interface_ioctl(scopes[i], SIOCDIFADDR, (uintptr_t)&in6) == -LINUX_EPERM);
        assert(net_ipv6_interface_ioctl(scopes[i], SIOCDELRT, (uintptr_t)&in6route) == -LINUX_EPERM);
    }
    current.cap_effective = 0;
    check_ipv6_ack(command, &address, sizeof(address), -LINUX_EPERM);
    check_ipv6_ack(command, &route, sizeof(route), -LINUX_EPERM);
    assert(net_ipv6_interface_ioctl(scopes[0], SIOCDIFADDR, (uintptr_t)&in6) == -LINUX_EPERM);
    assert(net_ipv6_interface_ioctl(scopes[0], SIOCDELRT, (uintptr_t)&in6route) == -LINUX_EPERM);
    assert(!scoped_ipv6[0].mutations && !scoped_ipv6[1].mutations && !updates);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    check_ipv6_ack(command, &address, sizeof(address), 0);
    assert(!scoped_ipv6[0].has_address && scoped_ipv6[1].has_address);
    check_ipv6_event(listeners, RTM_DELADDR, &address.ip);
    check_ipv6_ack(command, &route, sizeof(route), 0);
    assert(!scoped_ipv6[0].has_route && scoped_ipv6[1].has_route);
    check_ipv6_event(listeners, RTM_DELROUTE, &route.ip);
    address.h.nlmsg_type = RTM_NEWADDR;
    address.h.nlmsg_flags |= NLM_F_REPLACE;
    route.h.nlmsg_type = RTM_NEWROUTE;
    route.h.nlmsg_flags |= NLM_F_CREATE | NLM_F_APPEND;
    check_ipv6_ack(command, &address, sizeof(address), 0);
    check_ipv6_event(listeners, RTM_NEWADDR, &address.ip);
    check_ipv6_ack(command, &route, sizeof(route), 0);
    check_ipv6_event(listeners, RTM_NEWROUTE, &route.ip);
    check_ipv6_ack(command, &route, sizeof(route), -LINUX_EEXIST);
    assert(!net_ipv6_interface_ioctl(scopes[0], SIOCDIFADDR, (uintptr_t)&in6));
    check_ipv6_event(listeners, RTM_DELADDR, &address.ip);
    assert(!net_ipv6_interface_ioctl(scopes[0], SIOCDELRT, (uintptr_t)&in6route));
    check_ipv6_event(listeners, RTM_DELROUTE, &route.ip);
    assert(!net_ipv6_interface_ioctl(scopes[0], SIOCSIFADDR, (uintptr_t)&in6));
    check_ipv6_event(listeners, RTM_NEWADDR, &address.ip);
    assert(!net_ipv6_interface_ioctl(scopes[0], SIOCADDRT, (uintptr_t)&in6route));
    check_ipv6_event(listeners, RTM_NEWROUTE, &route.ip);
    assert(scoped_ipv6[0].mutations == 8 && !scoped_ipv6[1].mutations && !updates);
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    task_netlink_release(&files[command]); files[command] = (struct task_file){0};
    for (unsigned i = 0; i < 3; ++i) {
        task_netlink_release(&files[listeners[i]]);
        files[listeners[i]] = (struct task_file){0};
    }
    for (unsigned i = 0; i < 2; ++i) {
        put_net(scopes[i]);
        put_user_ns(owners[i]);
    }
    memset(scoped_ipv6, 0, sizeof(scoped_ipv6));
    net_namespace_reap();
    assert(!nl_snapshots && allocations == baseline);
    puts("PASS scoped IPv6 control dumps, mutations, notifications, proc and owner authority");
}

/** @brief Check controller replies using their public wire attributes. */
static void check_ctrl_reply(const unsigned char *output, unsigned bytes, uint32_t port, bool dump)
{
    const struct nlmsghdr *header = (const void *)output;
    assert(bytes >= NLMSG_HDRLEN + GENL_HDRLEN && header->nlmsg_len == bytes);
    assert(header->nlmsg_type == GENL_ID_CTRL && header->nlmsg_seq == 901);
    assert(header->nlmsg_pid == port && header->nlmsg_flags == (dump ? NLM_F_MULTI : 0));
    const struct genlmsghdr *body = (const void *)(header + 1);
    assert(body->cmd == CTRL_CMD_NEWFAMILY && body->version == 2 && !body->reserved);
    unsigned found = 0;
    for (unsigned offset = NLMSG_HDRLEN + GENL_HDRLEN; offset < bytes;) {
        const struct nlattr *attr = (const void *)(output + offset);
        assert(bytes - offset >= NLA_HDRLEN && attr->nla_len >= NLA_HDRLEN);
        assert(attr->nla_len <= bytes - offset);
        const void *value = attr + 1;
        uint32_t number;
        switch (attr->nla_type) {
        case CTRL_ATTR_FAMILY_NAME:
            assert(attr->nla_len == 11 && !memcmp(value, "nlctrl", 7)); found |= 1; break;
        case CTRL_ATTR_FAMILY_ID: {
            uint16_t id;
            assert(attr->nla_len == 6); memcpy(&id, value, sizeof(id));
            assert(id == 16); found |= 2; break;
        }
        case CTRL_ATTR_VERSION:
        case CTRL_ATTR_HDRSIZE:
        case CTRL_ATTR_MAXATTR:
            assert(attr->nla_len == 8); memcpy(&number, value, sizeof(number));
            assert(number == (attr->nla_type == CTRL_ATTR_VERSION ? 2u : 0u));
            found |= 1u << attr->nla_type; break;
        case CTRL_ATTR_OPS: {
            const struct nlattr *entry = value;
            assert(entry->nla_len == 20 && entry->nla_type == 1);
            const struct nlattr *id = entry + 1;
            assert(id->nla_len == 8 && id->nla_type == CTRL_ATTR_OP_ID);
            memcpy(&number, id + 1, sizeof(number)); assert(number == CTRL_CMD_GETFAMILY);
            const struct nlattr *flags = (const void *)((const unsigned char *)id + 8);
            assert(flags->nla_len == 8 && flags->nla_type == CTRL_ATTR_OP_FLAGS);
            memcpy(&number, flags + 1, sizeof(number));
            assert(number == (GENL_CMD_CAP_DO | GENL_CMD_CAP_DUMP)); found |= 64; break;
        }
        case CTRL_ATTR_MCAST_GROUPS: {
            const struct nlattr *entry = value;
            assert(entry->nla_len == 24 && entry->nla_type == 1);
            const struct nlattr *id = entry + 1;
            assert(id->nla_len == 8 && id->nla_type == CTRL_ATTR_MCAST_GRP_ID);
            memcpy(&number, id + 1, sizeof(number)); assert(number == 16);
            const struct nlattr *name = (const void *)((const unsigned char *)id + 8);
            assert(name->nla_len == 11 && name->nla_type == CTRL_ATTR_MCAST_GRP_NAME);
            assert(!memcmp(name + 1, "notify", 7)); found |= 128; break;
        }
        default: assert(false);
        }
        offset += NLA_ALIGN(attr->nla_len);
    }
    assert(found == (1u | 2u | 8u | 16u | 32u | 64u | 128u));
}

/** @brief Preserve Linux error payloads and sequence for generic control failures. */
static void check_ctrl_error(int fd, const void *request, unsigned length, int error)
{
    assert(send_req(fd, request, length) == (int)length);
    unsigned char output[8192];
    int count = receive(fd, output, sizeof(output));
    assert(count == (int)(NLMSG_HDRLEN + sizeof(int32_t) + length));
    const struct nlmsghdr *header = (const void *)output;
    const struct nlmsghdr *original = request;
    assert(header->nlmsg_type == NLMSG_ERROR && header->nlmsg_seq == original->nlmsg_seq);
    const struct nlmsgerr *reply = (const void *)(header + 1);
    assert(reply->error == error && !memcmp(&reply->msg, request, length));
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
}

/** @brief Exercise real generic controller lookup, dump, queue rollback and retained scope. */
static void check_generic_netlink(void)
{
    unsigned baseline = allocations;
    struct net *scope;
    assert(!IS_ERR(scope = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    current.nsproxy->net_ns = scope;
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC,
                      NETLINK_GENERIC, 0, 0);
    assert(fd >= 0 && (fd_flags[fd] & RELIEFOS_FD_CLOEXEC));
    assert(refcount_read(&scope->ns.count) == 2);
    const struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_pid = 901};
    assert(!call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0));
    current.nsproxy->net_ns = NULL;
    struct {
        struct nlmsghdr header;
        struct genlmsghdr body;
        struct nlattr attr;
        char name[16];
    } query = {
        .header = {.nlmsg_len = 32, .nlmsg_type = GENL_ID_CTRL,
                   .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 901},
        .body = {.cmd = CTRL_CMD_GETFAMILY, .version = 1},
        .attr = {.nla_len = 11, .nla_type = CTRL_ATTR_FAMILY_NAME}, .name = "nlctrl"
    };
    unsigned char output[8192];
    assert(send_req(fd, &query, 32) == 32);
    struct sockaddr_nl source = {0}; uint32_t source_size = sizeof(source);
    int count = task_netlink_recv(&files[fd], output, sizeof(output), MSG_DONTWAIT,
                                  (uintptr_t)&source, (uintptr_t)&source_size);
    assert(count > 0 && source.nl_family == AF_NETLINK && !source.nl_pid && !source.nl_groups);
    check_ctrl_reply(output, (unsigned)count, 901, false);
    assert(!nl_snapshots); /* Generic membership must never capture route baselines. */
    /* A final attribute needs no trailing alignment bytes, and reserved tail bytes are ignored. */
    query.header.nlmsg_len = 31;
    assert(send_req(fd, &query, 31) == 31);
    count = receive(fd, output, sizeof(output));
    assert(count > 0); check_ctrl_reply(output, (unsigned)count, 901, false);
    unsigned char padded[152] = {0};
    memcpy(padded, &query, 31);
    assert(send_req(fd, padded, sizeof(padded)) == sizeof(padded));
    count = receive(fd, output, sizeof(output));
    assert(count > 0); check_ctrl_reply(output, (unsigned)count, 901, false);
    query.header.nlmsg_len = 32;
    unsigned char batch[64];
    memcpy(batch, &query, 32); memcpy(batch + 32, &query, 32);
    assert(send_req(fd, batch, sizeof(batch)) == sizeof(batch));
    count = receive(fd, output, sizeof(output));
    assert(count > 0);
    unsigned first_size = ((struct nlmsghdr *)(void *)output)->nlmsg_len;
    assert((unsigned)count == first_size * 2);
    check_ctrl_reply(output, first_size, 901, false);
    check_ctrl_reply(output + first_size, first_size, 901, false);
    query.header.nlmsg_flags |= NLM_F_ACK;
    query.header.nlmsg_len = 28; query.attr.nla_type = CTRL_ATTR_FAMILY_ID; query.attr.nla_len = 6;
    uint16_t id = GENL_ID_CTRL; memcpy(query.name, &id, sizeof(id));
    assert(send_req(fd, &query, 28) == 28);
    count = receive(fd, output, sizeof(output));
    struct nlmsghdr *reply = (void *)output;
    unsigned family_size = NLMSG_ALIGN(reply->nlmsg_len);
    assert(count == (int)family_size);
    check_ctrl_reply(output, family_size, 901, false);
    count = receive(fd, output, sizeof(output));
    assert(count == (int)(NLMSG_HDRLEN + sizeof(struct nlmsgerr)));
    reply = (void *)output;
    assert(reply->nlmsg_type == NLMSG_ERROR && !((struct nlmsgerr *)(reply + 1))->error);
    assert(reply->nlmsg_seq == query.header.nlmsg_seq);
    query.header.nlmsg_flags = NLM_F_REQUEST;
    id = 1023; memcpy(query.name, &id, sizeof(id));
    check_ctrl_error(fd, &query, 28, -LINUX_ENOENT);
    query.header.nlmsg_len = 32; query.attr.nla_type = CTRL_ATTR_FAMILY_NAME; query.attr.nla_len = 12;
    memcpy(query.name, "nl80211", 8);
#ifdef CONFIG_WLAN
    assert(send_req(fd, &query, 32) == 32);
    count = receive(fd, output, sizeof(output));
    assert(count > 0 && ((struct nlmsghdr *)(void *)output)->nlmsg_type == GENL_ID_CTRL);
#else
    check_ctrl_error(fd, &query, 32, -LINUX_ENOENT);
#endif
    query.attr.nla_len = 10; memcpy(query.name, "nlctrl", 6);
    check_ctrl_error(fd, &query, 32, -LINUX_EINVAL);
    query.header.nlmsg_flags |= NLM_F_DUMP;
    check_ctrl_error(fd, &query, 32, -LINUX_EINVAL);
    query.header.nlmsg_flags = NLM_F_REQUEST;
    query.attr.nla_len = 4;
    check_ctrl_error(fd, &query, 32, -LINUX_EINVAL);
    query.attr.nla_len = 5; query.attr.nla_type = CTRL_ATTR_FAMILY_ID;
    check_ctrl_error(fd, &query, 32, -LINUX_ERANGE);
    query.header.nlmsg_len = 20;
    check_ctrl_error(fd, &query, 20, -LINUX_EINVAL);
    query.header.nlmsg_type = 1023;
    check_ctrl_error(fd, &query, 20, -LINUX_ENOENT);
    query.header.nlmsg_type = GENL_ID_CTRL; query.body.cmd = CTRL_CMD_DELFAMILY;
    check_ctrl_error(fd, &query, 20, -LINUX_EOPNOTSUPP);
    query.body.cmd = CTRL_CMD_GETFAMILY;
    query.header.nlmsg_len = 16;
    check_ctrl_error(fd, &query, 16, -LINUX_EINVAL);
    query.header.nlmsg_len = 20;
    const uint16_t ignored_types[] = {GENL_ID_CTRL, NLMSG_NOOP};
    for (unsigned i = 0; i < 2; ++i) {
        query.header.nlmsg_type = ignored_types[i];
        query.header.nlmsg_flags = i ? NLM_F_REQUEST | NLM_F_ACK : NLM_F_ACK;
        assert(send_req(fd, &query, 20) == 20);
        count = receive(fd, output, sizeof(output));
        assert(count == (int)(NLMSG_HDRLEN + sizeof(struct nlmsgerr)));
        reply = (void *)output;
        assert(reply->nlmsg_type == NLMSG_ERROR && !((struct nlmsgerr *)(reply + 1))->error);
    }
    query.header.nlmsg_type = GENL_ID_CTRL;
    query.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    for (int failure = 0; failure < 3; ++failure) {
        unsigned before = allocations;
        allocation_fail_after = failure;
        assert(send_req(fd, &query, 20) == -LINUX_ENOMEM);
        allocation_fail_after = -1;
        assert(allocations == before && !nl_socket(&files[fd])->queued_bytes);
        assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    }
    int budget = 8192;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_RCVBUF, (uintptr_t)&budget, sizeof(budget)));
    assert(send_req(fd, &query, 20) == 20);
    assert(send_req(fd, &query, 20) == -LINUX_ENOBUFS);
    count = receive_dump(fd, output, sizeof(output));
    unsigned controller_size = ((struct nlmsghdr *)(void *)output)->nlmsg_len;
    assert(count >= (int)controller_size);
    check_ctrl_reply(output, controller_size, 901, true);
    assert(receive(fd, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(send_req(fd, &query, 20) == 20);
    assert(receive_dump(fd, output, sizeof(output)) > 0);
    uint32_t group = 16;
    assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                 (uintptr_t)&group, sizeof(group)));
    assert(!nl_snapshots);
    group = 1;
    assert(call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP,
                (uintptr_t)&group, sizeof(group)) == -LINUX_EINVAL);
    uint32_t memberships = 0, size = sizeof(memberships);
    assert(!call(__NR_getsockopt, fd, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS,
                 (uintptr_t)&memberships, (uintptr_t)&size));
    assert(size == 4 && memberships == 0x8000);
    group = 16;
    assert(!call(__NR_setsockopt, fd, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP,
                 (uintptr_t)&group, sizeof(group)));
    /* Final close also releases a pending multipart reply and the creating scope. */
    assert(send_req(fd, &query, 20) == 20);
    put_net(scope);
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    net_namespace_reap();
    assert(allocations == baseline && !netlink_sockets && !nl_snapshots);
    puts("PASS generic netlink nlctrl lookup/dump, Linux errors, ACK, groups, queues and creating scope");
}

/** @brief Reproduce udev's indexed rename and observe the public name and move events. */
static void check_link_rename(void)
{
    unsigned baseline = allocations;
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces, .cap_effective = 1ULL << CAP_NET_ADMIN};
    int command = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    int listener = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    int events = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT, 0, 0);
    assert(command >= 0 && listener >= 0 && events >= 0);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK};
    assert(!call(__NR_bind, listener, (uintptr_t)&address, sizeof(address), 0, 0));
    address.nl_groups = 1;
    assert(!call(__NR_bind, events, (uintptr_t)&address, sizeof(address), 0, 0));
    struct {
        struct nlmsghdr header;
        struct ifinfomsg link;
        struct rtattr attribute;
        char name[NET_IF_NAME_LEN];
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_SETLINK,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK},
        .link = {.ifi_index = 2},
        .attribute = {.rta_len = sizeof(struct rtattr) + NET_IF_NAME_LEN, .rta_type = IFLA_IFNAME},
        .name = "enp0s3"};
    current.cap_effective = 0;
    check_ipv6_ack(command, &request, sizeof(request), -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    check_ipv6_ack(command, &request, sizeof(request), 0);
    assert(net_interface_index(NULL, "enp0s3") == 2 && !net_interface_index(NULL, "eth0"));
    char name[NET_IF_NAME_LEN];
    assert(net_interface_name(NULL, 2, name) && !strcmp(name, "enp0s3"));
    struct ifreq ifr = {.ifr_name = "enp0s3"};
    assert(!net_interface_ioctl(NULL, SIOCGIFINDEX, (uintptr_t)&ifr) && ifr.data.value == 2);
    memset(&ifr, 0, sizeof(ifr));
    ifr.data.value = 2;
    assert(!net_interface_ioctl(NULL, SIOCGIFNAME, (uintptr_t)&ifr) && !strcmp(ifr.ifr_name, "enp0s3"));
    unsigned char output[1024];
    int bytes = receive(listener, output, sizeof(output));
    assert(bytes > 0);
    const struct nlmsghdr *header = (const void *)output;
    assert(header->nlmsg_type == RTM_NEWLINK && !header->nlmsg_seq);
    const struct ifinfomsg *link = (const void *)(header + 1);
    assert(link->ifi_index == 2);
    const struct rtattr *attrs[IFLA_AF_SPEC + 1] = {0};
    assert(!nl_parse_attrs((const uint8_t *)(link + 1), bytes - sizeof(*header) - sizeof(*link), attrs, IFLA_AF_SPEC + 1));
    assert(attrs[IFLA_IFNAME] && !strcmp((const char *)(attrs[IFLA_IFNAME] + 1), "enp0s3"));
    bytes = receive(events, output, sizeof(output));
    static const char expected[] = "move@/devices/pci0000:00/0000:00:00.0/net/enp0s3\0ACTION=move\0"
        "DEVPATH=/devices/pci0000:00/0000:00:00.0/net/enp0s3\0SUBSYSTEM=net\0"
        "INTERFACE=enp0s3\0IFINDEX=2\0DEVPATH_OLD=/devices/pci0000:00/0000:00:00.0/net/eth0\0SEQNUM=";
    assert(bytes > (int)sizeof(expected) && !memcmp(output, expected, sizeof(expected) - 1));
    check_ipv6_ack(command, &request, sizeof(request), 0);
    assert(receive(listener, output, sizeof(output)) == -LINUX_EAGAIN);
    assert(receive(events, output, sizeof(output)) == -LINUX_EAGAIN);
    const char *invalid[] = {"", ".", "..", "bad/name", "bad:name", "bad name", "bad\tname",
                             "lo", "bad%q", "bad%d%d", "12345678901234%"};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        memset(request.name, 0, sizeof(request.name));
        strcpy(request.name, invalid[i]);
        int error = i == 0 ? 0 : i == 7 ? -LINUX_EEXIST : -LINUX_EINVAL;
        check_ipv6_ack(command, &request, sizeof(request), error);
        assert(net_interface_index(NULL, "enp0s3") == 2);
        assert(receive(listener, output, sizeof(output)) == -LINUX_EAGAIN);
        assert(receive(events, output, sizeof(output)) == -LINUX_EAGAIN);
    }
    memset(request.name, 'x', sizeof(request.name));
    check_ipv6_ack(command, &request, sizeof(request), -LINUX_EINVAL);
    strcpy(ifr.ifr_name, "enp0s3");
    strcpy((char *)ifr.data.pad, "nic%d");
    current.cap_effective = 0;
    assert(net_interface_ioctl(NULL, SIOCSIFNAME, (uintptr_t)&ifr) == -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    assert(!net_interface_ioctl(NULL, SIOCSIFNAME, (uintptr_t)&ifr));
    assert(net_interface_index(NULL, "nic0") == 2 && !net_interface_index(NULL, "enp0s3"));
    assert(net_interface_is_up(NULL, 2));
    strcpy(request.name, "eth0");
    check_ipv6_ack(command, &request, sizeof(request), 0);
    for (unsigned i = 0; i < 4; ++i) if (files[i].used) {
        task_netlink_release(&files[i]);
        files[i] = (struct task_file){0};
    }
    struct net *first, *second;
    assert(!IS_ERR(first = copy_net_ns(CLONE_NEWNET, NULL, NULL)) && !IS_ERR(second = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    current.nsproxy->net_ns = first;
    command = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(command >= 0);
    current.nsproxy->net_ns = second;
    request.link.ifi_index = NET_IF_LOOPBACK;
    strcpy(request.name, "eth0");
    check_ipv6_ack(command, &request, sizeof(request), 0);
    assert(net_interface_index(first, "eth0") == 1 && !net_interface_index(first, "lo"));
    assert(net_interface_index(second, "lo") == 1 && !net_interface_index(second, "eth0"));
    assert(net_interface_index(NULL, "eth0") == 2 && net_interface_index(NULL, "lo") == 1);
    task_netlink_release(&files[command]);
    files[command] = (struct task_file){0};
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces};
    put_net(first);
    put_net(second);
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS indexed interface rename: permission, ioctl, name collision and route/move notifications");
}

/** @brief Exercise networkd's DHCP address lifetime and prefix-route metric through rtnetlink. */
static void check_networkd_address(void)
{
    struct net_interface *iface = net_interface_get(NULL, 2);
    struct net_interface saved = *iface;
    struct task_struct saved_task = current;
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces, .cap_effective = 1ULL << CAP_NET_ADMIN};
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(fd >= 0);
    struct {
        struct nlmsghdr header;
        struct ifaddrmsg address;
        struct { struct rtattr attr; uint32_t value; } local, flags, metric;
        struct { struct rtattr attr; struct ifa_cacheinfo value; } cache;
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_NEWADDR,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_REPLACE},
        .address = {.ifa_family = AF_INET, .ifa_prefixlen = 24, .ifa_index = 2},
        .local = {{8, IFA_LOCAL}, __builtin_bswap32(0x0a00020f)},
        .flags = {{8, IFA_FLAGS}, 0x200}, /* IFA_F_NOPREFIXROUTE */
        .metric = {{8, 9}, 1024}, /* IFA_RT_PRIORITY */
        .cache = {{20, IFA_CACHEINFO}, {.ifa_prefered = 10, .ifa_valid = 20}},
    };
    check_ipv6_ack(fd, &request, sizeof(request), 0);
    assert(iface->config.local_ip == 0x0a00020f);
    struct { struct nlmsghdr header; struct ifaddrmsg address; } dump = {
        .header = {.nlmsg_len = sizeof(dump), .nlmsg_type = RTM_GETADDR,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP},
        .address = {.ifa_family = AF_INET, .ifa_index = 2},
    };
    assert(send_req(fd, &dump, sizeof(dump)) == sizeof(dump));
    unsigned char output[512];
    int bytes = receive_dump(fd, output, sizeof(output));
    struct nlmsghdr *header = (void *)output;
    assert(header->nlmsg_type == RTM_NEWADDR && bytes == (int)header->nlmsg_len);
    const struct rtattr *attrs[16] = {0};
    assert(!nl_parse_attrs(output + 24, header->nlmsg_len - 24, attrs, 16));
    uint32_t flags = 0, metric = 0;
    struct ifa_cacheinfo cache = {0};
    assert(attrs[IFA_FLAGS] && !nl_copy_attr(attrs[IFA_FLAGS], &flags, 4) && flags == 0x200);
    assert(attrs[9] && !nl_copy_attr(attrs[9], &metric, 4) && metric == 1024);
    assert(attrs[IFA_CACHEINFO] && !nl_copy_attr(attrs[IFA_CACHEINFO], &cache, sizeof(cache)));
    assert(cache.ifa_prefered == 10 && cache.ifa_valid == 20);
    struct net_ipv4_route routes[8];
    unsigned count = net_ipv4_routes(NULL, routes, 8);
    for (unsigned i = 0; i < count; ++i)
        assert(routes[i].ifindex != 2 || routes[i].mask != 0xffffff00);
    struct {
        struct nlmsghdr header;
        struct rtmsg route;
        struct { struct rtattr attr; uint32_t value; } gateway, interface, metric, source;
    } gateway = {
        .header = {.nlmsg_len = sizeof(gateway), .nlmsg_type = RTM_NEWROUTE,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_APPEND},
        .route = {.rtm_family = AF_INET, .rtm_table = RT_TABLE_MAIN,
            .rtm_protocol = 16, .rtm_type = RTN_UNICAST, .rtm_flags = RTNH_F_ONLINK}, /* RTPROT_DHCP */
        .gateway = {{8, RTA_GATEWAY}, __builtin_bswap32(0x0a000202)},
        .interface = {{8, RTA_OIF}, 2}, .metric = {{8, RTA_PRIORITY}, 1024},
        .source = {{8, RTA_PREFSRC}, __builtin_bswap32(0x0a00020f)},
    };
    check_ipv6_ack(fd, &gateway, sizeof(gateway), 0);
    check_ipv6_ack(fd, &gateway, sizeof(gateway), -LINUX_EEXIST);
    struct net_ipv4_path path;
    assert(!net_ipv4_route_lookup(NULL, 0x08080808, 0, 0, &path));
    assert(path.ifindex == 2 && path.source == 0x0a00020f && path.next_hop == 0x0a000202);
    gateway.header.nlmsg_type = RTM_DELROUTE;
    gateway.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    check_ipv6_ack(fd, &gateway, sizeof(gateway), 0);
    request.cache.value.ifa_prefered = 21;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EINVAL);
    assert(iface->config.local_ip == 0x0a00020f);
    uint64_t saved_time=uptime_ms;
    uptime_ms+=10000;
    net_interface_ipv4_poll(NULL);
    assert(iface->config.local_ip==0x0a00020f && (iface->ipv4_address.flags & IFA_F_DEPRECATED));
    uptime_ms+=10000;
    net_interface_ipv4_poll(NULL);
    assert(!iface->config.local_ip && !iface->config.gateway_ip);
    uptime_ms=saved_time;
    *iface = saved;
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    current = saved_task;
    puts("PASS networkd DHCP address lifetime, flags, metric and atomic validation");
}

/** @brief Exercise networkd's standalone IPv6 gateway creation through its actual socket entry. */
static void check_networkd_nexthop(void)
{
    struct task_struct saved = current;
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces, .cap_effective = 1ULL << CAP_NET_ADMIN};
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(fd >= 0);
    struct {
        struct nlmsghdr header;
        struct nhmsg nexthop;
        struct { struct rtattr attr; uint32_t value; } id, interface;
        struct { struct rtattr attr; struct in6_addr value; } gateway;
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_NEWNEXTHOP,
            .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL},
        .nexthop = {.nh_family = AF_INET6, .nh_protocol = RTPROT_RA},
        .id = {{8, 1}, 42}, .interface = {{8, 5}, 2},
        .gateway = {{20, 6}, {.s6_addr = {0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,2}}},
    };
    check_ipv6_ack(fd, &request, sizeof(request), 0);
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EEXIST);
    struct {
        struct nlmsghdr header;
        struct nhmsg nexthop;
        struct { struct rtattr attr; uint32_t value; } id;
    } get = {
        .header = {.nlmsg_len=sizeof(get),.nlmsg_type=RTM_GETNEXTHOP,.nlmsg_flags=NLM_F_REQUEST},
        .id={{8,NHA_ID},42},
    };
    assert(send_req(fd,&get,sizeof(get))==sizeof(get));
    unsigned char output[256];
    int bytes=receive(fd,output,sizeof(output));
    struct nlmsghdr *header=(void *)output;
    assert(bytes>24 && header->nlmsg_type==RTM_NEWNEXTHOP);
    const struct rtattr *attrs[NHA_FDB+1]={0};
    assert(!nl_parse_attrs(output+24,header->nlmsg_len-24,attrs,NHA_FDB+1));
    struct in6_addr gateway={0};
    uint32_t id=0;
    assert(attrs[NHA_ID] && !nl_copy_attr(attrs[NHA_ID],&id,4) && id==42);
    assert(attrs[NHA_GATEWAY] && !nl_copy_attr(attrs[NHA_GATEWAY],&gateway,16));
    assert(gateway.s6_addr[15]==2);
    request.header.nlmsg_flags=NLM_F_REQUEST|NLM_F_ACK|NLM_F_REPLACE;
    request.gateway.value.s6_addr[15]=3;
    check_ipv6_ack(fd,&request,sizeof(request),0);
    assert(net_nexthop_get(NULL,42)->gateway.ipv6.s6_addr[15]==3);
    request.header.nlmsg_type = RTM_DELNEXTHOP;
    request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    check_ipv6_ack(fd, &request, sizeof(request), 0);
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_ENOENT);
    task_netlink_release(&files[fd]); files[fd] = (struct task_file){0};
    namespaces.net_ns = NULL;
    current = saved;
    puts("PASS networkd standalone nexthop creation and removal");
}

/** @brief Exercise networkd's nested IPv6 link policy and retained socket scope. */
static void check_link_addrgen(void)
{
    unsigned baseline = allocations;
    struct task_struct saved = current;
    struct net *scope = NULL;
    assert(!IS_ERR(scope = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
    namespaces.net_ns = NULL;
    current = (struct task_struct){.nsproxy = &namespaces, .cap_effective = 1ULL << CAP_NET_ADMIN};
    current.nsproxy->net_ns = scope;
    int fd = (int)call(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE, 0, 0);
    assert(fd >= 0);
    current.nsproxy->net_ns = NULL;
    struct {
        struct nlmsghdr header;
        struct ifinfomsg link;
        struct rtattr af, ipv6, mode;
        uint8_t value, padding[3];
    } request = {
        .header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_SETLINK,
                   .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK},
        .link = {.ifi_index = NET_IF_LOOPBACK},
        .af = {.rta_len = 16, .rta_type = IFLA_AF_SPEC | NLA_F_NESTED},
        .ipv6 = {.rta_len = 12, .rta_type = AF_INET6 | NLA_F_NESTED},
        .mode = {.rta_len = 5, .rta_type = IFLA_INET6_ADDR_GEN_MODE},
        .value = IN6_ADDR_GEN_MODE_NONE};
    check_ipv6_ack(fd, &request, sizeof(request), 0);
    assert(addrgen_control.ns == scope && addrgen_control.ifindex == NET_IF_LOOPBACK &&
           addrgen_control.mode == IN6_ADDR_GEN_MODE_NONE && addrgen_control.updates == 1);
    unsigned char output[1024];
    struct { struct nlmsghdr header; struct ifinfomsg link; } query = {
        .header = {.nlmsg_len = sizeof(query), .nlmsg_type = RTM_GETLINK, .nlmsg_flags = NLM_F_REQUEST},
        .link = {.ifi_index = NET_IF_LOOPBACK}};
    assert(send_req(fd, &query, sizeof(query)) == sizeof(query));
    int bytes = receive(fd, output, sizeof(output));
    assert(bytes > (int)sizeof(query));
    const struct rtattr *attrs[IFLA_AF_SPEC + 1] = {0}, *families[AF_INET6 + 1] = {0};
    const struct rtattr *modes[IFLA_INET6_ADDR_GEN_MODE + 1] = {0};
    assert(!nl_parse_attrs(output + sizeof(query), bytes - sizeof(query), attrs, IFLA_AF_SPEC + 1));
    assert(attrs[IFLA_AF_SPEC]);
    assert(!nl_parse_attrs((const void *)(attrs[IFLA_AF_SPEC] + 1),
        attrs[IFLA_AF_SPEC]->rta_len - sizeof(struct rtattr), families, AF_INET6 + 1));
    assert(families[AF_INET6]);
    assert(!nl_parse_attrs((const void *)(families[AF_INET6] + 1),
        families[AF_INET6]->rta_len - sizeof(struct rtattr), modes, IFLA_INET6_ADDR_GEN_MODE + 1));
    assert(modes[IFLA_INET6_ADDR_GEN_MODE] &&
           *(const uint8_t *)(modes[IFLA_INET6_ADDR_GEN_MODE] + 1) == IN6_ADDR_GEN_MODE_NONE);
    current.cap_effective = 0;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_ADMIN;
    request.mode.rta_len = 4;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EINVAL);
    request.mode.rta_len = 5;
    request.value = IN6_ADDR_GEN_MODE_STABLE_PRIVACY;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EOPNOTSUPP);
    request.value = 255;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EINVAL);
    request.value = IN6_ADDR_GEN_MODE_EUI64;
    request.ipv6.rta_type = AF_INET;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_EOPNOTSUPP);
    request.ipv6.rta_type = AF_INET6;
    request.af.rta_type = IFLA_AF_SPEC;
    addrgen_control.error = -LINUX_ENOMEM;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_ENOMEM);
    addrgen_control.error = 0;
    assert(addrgen_control.updates == 1 && addrgen_control.mode == IN6_ADDR_GEN_MODE_NONE);
    check_ipv6_ack(fd, &request, sizeof(request), 0);
    assert(addrgen_control.updates == 2 && !addrgen_control.mode);
    request.link.ifi_index = 2;
    check_ipv6_ack(fd, &request, sizeof(request), -LINUX_ENODEV);
    task_netlink_release(&files[fd]);
    files[fd] = (struct task_file){0};
    addrgen_control.ns = NULL;
    addrgen_control.ifindex = 0;
    put_net(scope);
    namespaces.net_ns = NULL;
    current = saved;
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS nested IPv6 link policy: networkd wire format, dump, socket scope, errors and authority");
}

#ifdef CONFIG_WLAN
#include "nl80211_control_fixture.h"
#endif

int main(void)
{
    check_generic_netlink();
    check_netlink_buffers();
    check_netlink_buffer_limits();
    check_netlink_namespace_ports();
    check_netlink_namespace_delivery();
    check_ipv4_address_flags();
    check_netlink_namespace_events();
    check_netlink_namespace_failures();
    check_netlink_reuseaddr();
    check_uevent_userspace_delivery();
    assert(!net_interface_register(2));
#ifdef CONFIG_WLAN
    check_wireless_scan_dump();
    check_wireless_connection();
    check_wireless_bitrates();
    check_wireless_security();
    check_wireless_external_auth();
    check_wireless_key_lifetime();
#endif
    check_networkd_address();
    check_networkd_nexthop();
    check_network_service_groups();
    check_netlink_interface_scopes();
    check_netlink_interface_authority();
    check_scoped_ipv4_routes();
    check_scoped_link_events();
    check_scoped_ipv4_events();
    check_scoped_ipv6_control();
    check_netlink_metadata_options();
    check_netlink_filter();
    check_link_rename();
    check_link_addrgen();
    net_config.local_ip=0x0a00020f; net_config.subnet_mask=0xffffff00;
    int fd = (int)call(__NR_socket,AF_NETLINK,SOCK_RAW|SOCK_NONBLOCK,NETLINK_ROUTE,0,0);
    assert(fd >= 0 && files[fd].socket_ino);
    check_route_completion(fd);
    check_bridge_dump(fd);
    check_neighbor_dumps(fd);
    check_nexthop_dump(fd);
    check_dump_boundaries(fd);
    check_netlink_datagram_tail(fd);
    struct { struct nlmsghdr h; struct ifinfomsg m; } link = {
        .h={.nlmsg_len=sizeof(link),.nlmsg_type=RTM_GETLINK,.nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=42},
        .m={.ifi_family=AF_UNSPEC}};
    assert(send_req(fd,&link,sizeof(link)) == sizeof(link));
    unsigned char output[8192]; int count, found_lo=0, found_eth=0, done=0;
    while ((count=receive(fd,output,sizeof(output))) > 0) {
        for (unsigned pos=0; pos+sizeof(struct nlmsghdr)<=(unsigned)count;) {
            struct nlmsghdr *h=(void *)(output+pos);
            assert(h->nlmsg_len>=sizeof(*h) && h->nlmsg_len<=(unsigned)count-pos && h->nlmsg_seq==42);
            if (h->nlmsg_type == RTM_NEWLINK) {
                struct ifinfomsg *m=(void *)(h+1);
                found_lo |= m->ifi_index==1; found_eth |= m->ifi_index==2;
            }
            done |= h->nlmsg_type==NLMSG_DONE;
            pos += NLMSG_ALIGN(h->nlmsg_len);
        }
    }
    assert(count == -LINUX_EAGAIN && found_lo && found_eth && done);
    /* A present Ethernet device remains enumerable while PHY negotiates. */
    nic_ready=false;
    assert(send_req(fd,&link,sizeof(link))==sizeof(link));
    count=receive_dump(fd,output,sizeof(output));
    assert(count>0);
    found_eth=0;
    for (unsigned pos=0;pos+sizeof(struct nlmsghdr)<=(unsigned)count;) {
        struct nlmsghdr *h=(void *)(output+pos);
        if (h->nlmsg_type==RTM_NEWLINK && ((struct ifinfomsg *)(h+1))->ifi_index==2) {
            struct ifinfomsg *m=(void *)(h+1);
            assert((m->ifi_flags&IFF_UP) && !(m->ifi_flags&(IFF_RUNNING|0x10000u)));
            found_eth=1;
        }
        pos+=NLMSG_ALIGN(h->nlmsg_len);
    }
    assert(found_eth);
    nic_ready=true;
    /* Accept rtgenmsg dumps with one payload byte plus padding. */
    struct { struct nlmsghdr h; uint8_t family, pad[3]; } generic = {
        .h={.nlmsg_len=sizeof(generic),.nlmsg_type=RTM_GETLINK,
            .nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=71},.family=AF_UNSPEC};
    assert(send_req(fd,&generic,sizeof(generic)) == sizeof(generic));
    count=receive_dump(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_NEWLINK);
    generic.family=AF_INET6;
    assert(send_req(fd,&generic,sizeof(generic)) == sizeof(generic));
    count=receive_dump(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_NEWLINK);
    generic.family=AF_INET;
    assert(send_req(fd,&generic,sizeof(generic)) == sizeof(generic));
    count=receive_dump(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_NEWLINK);
    generic.family=AF_UNSPEC;
    generic.h.nlmsg_type=RTM_GETADDR; generic.h.nlmsg_seq=72;
    assert(send_req(fd,&generic,sizeof(generic)) == sizeof(generic));
    count=receive_dump(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_NEWADDR);
    generic.h.nlmsg_type=RTM_GETROUTE; generic.h.nlmsg_seq=73; generic.family=AF_INET6;
    assert(send_req(fd,&generic,sizeof(generic)) == sizeof(generic));
    count=receive_dump(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_NEWROUTE);
    struct { struct nlmsghdr h; struct ifaddrmsg m; } addr = {
        .h={.nlmsg_len=sizeof(addr),.nlmsg_type=RTM_GETADDR,.nlmsg_flags=NLM_F_REQUEST|NLM_F_DUMP,.nlmsg_seq=43},
        .m={.ifa_family=AF_INET6}};
    assert(send_req(fd,&addr,sizeof(addr)) == sizeof(addr));
    count=receive_dump(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_NEWADDR);
    while (receive(fd,output,sizeof(output))>0) {}
    struct { struct nlmsghdr h; struct ifaddrmsg m; struct rtattr a; unsigned char ip[16]; } change = {
        .h={.nlmsg_len=sizeof(change),.nlmsg_type=RTM_NEWADDR,.nlmsg_flags=NLM_F_REQUEST|NLM_F_ACK,.nlmsg_seq=44},
        .m={.ifa_family=AF_INET6,.ifa_prefixlen=64,.ifa_index=2},
        .a={.rta_len=20,.rta_type=IFA_LOCAL},.ip={0x20,0x01,0x0d,0xb8}};
    assert(send_req(fd,&change,sizeof(change)) == sizeof(change));
    count=receive(fd,output,sizeof(output));
    assert(count>= (int)(sizeof(struct nlmsghdr)+sizeof(struct nlmsgerr)) &&
           ((struct nlmsghdr *)output)->nlmsg_type==NLMSG_ERROR &&
           ((struct nlmsgerr *)(output+sizeof(struct nlmsghdr)))->error==-LINUX_EPERM && updates==0);
    current.cap_effective=1ULL<<CAP_NET_ADMIN;
    change.h.nlmsg_flags |= NLM_F_CREATE|NLM_F_EXCL;
    assert(send_req(fd,&change,sizeof(change)) == sizeof(change));
    count=receive(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsgerr *)(output+sizeof(struct nlmsghdr)))->error==0 && updates==1);
    change.a.rta_len=2;
    assert(send_req(fd,&change,sizeof(change)) == sizeof(change));
    count=receive(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsgerr *)(output+sizeof(struct nlmsghdr)))->error==-LINUX_EINVAL && updates==1);
    struct { struct nlmsghdr h; struct rtmsg m; struct rtattr dst; uint8_t ip[16];
             struct rtattr oif; uint32_t index; } route={
        .h={.nlmsg_len=sizeof(route),.nlmsg_type=RTM_NEWROUTE,
            .nlmsg_flags=NLM_F_REQUEST|NLM_F_ACK|NLM_F_CREATE|NLM_F_EXCL,.nlmsg_seq=45},
        .m={.rtm_family=AF_INET6,.rtm_dst_len=64,.rtm_table=RT_TABLE_MAIN,.rtm_type=RTN_UNICAST},
        .dst={.rta_len=20,.rta_type=RTA_DST},.ip={0x20,1,0x0d,0xb8},
        .oif={.rta_len=8,.rta_type=RTA_OIF},.index=2};
    assert(send_req(fd,&route,sizeof(route))==sizeof(route));
    count=receive(fd,output,sizeof(output));
    assert(count>0 && ((struct nlmsgerr *)(output+sizeof(struct nlmsghdr)))->error==0 && updates==2);
    int listener=(int)call(__NR_socket,AF_NETLINK,SOCK_RAW|SOCK_NONBLOCK,NETLINK_ROUTE,0,0);
    assert(listener>=0 && files[listener].socket_ino!=files[fd].socket_ino);
    struct sockaddr_nl bind_address={.nl_family=AF_NETLINK,.nl_groups=RTMGRP_IPV6_IFADDR};
    assert(call(__NR_bind,listener,(uintptr_t)&bind_address,sizeof(bind_address),0,0)==0);
    additional_address=true; netlink_ipv6_changed(NULL);
    struct sockaddr_nl source={0}; uint32_t source_size=sizeof(source);
    count=task_netlink_recv(&files[listener],output,sizeof(output),0,(uintptr_t)&source,(uintptr_t)&source_size);
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_NEWADDR &&
           ((struct nlmsghdr *)output)->nlmsg_seq==0 && source.nl_pid==0 &&
           source.nl_groups==RTMGRP_IPV6_IFADDR && source_size==sizeof(source));
    additional_address=false; netlink_ipv6_changed(NULL);
    count=receive(listener,output,sizeof(output));
    assert(count>0 && ((struct nlmsghdr *)output)->nlmsg_type==RTM_DELADDR);
    for (unsigned i=0;i<10;++i) { additional_address=!additional_address; netlink_ipv6_changed(NULL); }
    assert(task_netlink_poll(&files[listener],POLLIN)&POLLERR);
    assert(receive(listener,output,sizeof(output))==-LINUX_ENOBUFS);
    while (receive(listener,output,sizeof(output))>0) {}
    task_netlink_release(&files[listener]);
    struct in6_ifreq in6={.ifr6_addr.s6_addr={0x20,1,0x0d,0xb8},.ifr6_prefixlen=64,.ifr6_ifindex=2};
    current.cap_effective=0;
    assert(net_ipv6_interface_ioctl(NULL, SIOCSIFADDR,(uintptr_t)&in6)==-LINUX_EPERM && updates==2);
    current.cap_effective=1ULL<<CAP_NET_ADMIN;
    assert(net_ipv6_interface_ioctl(NULL, SIOCSIFADDR,(uintptr_t)&in6)==0 && updates==3);
    struct in6_rtmsg in6route={.rtmsg_dst.s6_addr={0x20,1,0x0d,0xb8},.rtmsg_dst_len=64,
                               .rtmsg_flags=RTF_UP,.rtmsg_ifindex=2};
    assert(net_ipv6_interface_ioctl(NULL, SIOCADDRT,(uintptr_t)&in6route)==0 && updates==4);
    struct ifreq ifr={.ifr_name="lo"};
    assert(net_interface_ioctl(NULL, SIOCGIFINDEX,(uintptr_t)&ifr)==0 && ifr.data.value==1);
    memset(&ifr,0,sizeof(ifr)); ifr.data.value=1;
    assert(net_interface_ioctl(NULL, SIOCGIFNAME,(uintptr_t)&ifr)==0 && !strcmp(ifr.ifr_name,"lo"));
    nic_ready=nic_present=false;
    net_interface_remove(2);
    strcpy(ifr.ifr_name,"lo");
    assert(net_interface_ioctl(NULL, SIOCGIFINDEX,(uintptr_t)&ifr)==0 && ifr.data.value==1);
    memset(&ifr,0,sizeof(ifr)); ifr.data.value=1;
    assert(net_interface_ioctl(NULL, SIOCGIFNAME,(uintptr_t)&ifr)==0 && !strcmp(ifr.ifr_name,"lo"));
    strcpy(ifr.ifr_name,"eth0");
    assert(net_interface_ioctl(NULL, SIOCGIFINDEX,(uintptr_t)&ifr)==-LINUX_ENODEV);
    nic_ready=nic_present=true;
    assert(!net_interface_register(2));
    memset(&ifr,0,sizeof(ifr)); ifr.data.value=2;
    assert(net_interface_ioctl(NULL, SIOCGIFNAME,(uintptr_t)&ifr)==0 && !strcmp(ifr.ifr_name,"eth0"));
    strcpy(ifr.ifr_name,"eth0");
    ifr.data.flags=0;
    link_changes=0;
    assert(net_interface_ioctl(NULL, SIOCSIFFLAGS,(uintptr_t)&ifr)==0 && link_changes==1);
    assert(net_interface_ioctl(NULL, SIOCSIFFLAGS,(uintptr_t)&ifr)==0 && link_changes==1);
    char text[2048]={0}; struct text_stream stream={.buffer=text,.capacity=sizeof(text)-1};
    assert(net_proc_emit(&stream,"if_inet6")==0);
    assert(strstr(text,"00000000000000000000000000000001 01 80 10 80 lo\n"));
    memset(text,0,sizeof(text)); stream=(struct text_stream){.buffer=text,.capacity=sizeof(text)-1};
    assert(net_proc_emit(&stream,"ipv6_route")==0 && strstr(text," 80 00000000000000000000000000000000 00 "));
    memset(text,0,sizeof(text)); stream=(struct text_stream){.buffer=text,.capacity=sizeof(text)-1};
    assert(net_proc_emit(&stream,"tcp6")==0 && !strcmp(text,"tcp6\n"));
    task_netlink_release(&files[fd]);
    net_interface_remove(2);
    net_namespace_reap();
    assert(!allocations);
    puts("PASS route-netlink dumps/updates, rtgenmsg requests, multicast/overflow, IPv6 ioctl and proc");
    return 0;
}
#else
int main(void) { fputs("IPv6 route-netlink control is missing\n", stderr); return 1; }
#endif
