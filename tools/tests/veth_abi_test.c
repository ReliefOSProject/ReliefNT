/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

struct link_request {
    struct nlmsghdr header;
    struct ifinfomsg link;
    unsigned char attrs[4096];
};

static void check(bool condition, const char *operation)
{
    if (condition) return;
    fprintf(stderr, "veth ABI: %s (errno=%d)\n", operation, errno);
    if (getpid() == 1) reboot(RB_POWER_OFF);
    exit(1);
}

static int route_socket(unsigned groups)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_groups = groups};
    check(fd >= 0 && bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0,
          "open route socket");
    return fd;
}

static struct link_request link_request(unsigned type, unsigned flags, unsigned index)
{
    return (struct link_request){
        .header = {.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)),
                   .nlmsg_type = type, .nlmsg_flags = NLM_F_REQUEST | flags},
        .link = {.ifi_index = index},
    };
}

static struct rtattr *attribute(struct link_request *request, unsigned type,
                                 const void *data, size_t length)
{
    unsigned start = NLMSG_ALIGN(request->header.nlmsg_len);
    struct rtattr *attr = (void *)((unsigned char *)request + start);
    size_t size = RTA_ALIGN(RTA_LENGTH(length));
    check(start + size <= sizeof(*request), "attribute capacity");
    memset(attr, 0, size);
    attr->rta_type = type;
    attr->rta_len = RTA_LENGTH(length);
    if (length) memcpy(RTA_DATA(attr), data, length);
    request->header.nlmsg_len = start + size;
    return attr;
}

static void end_attribute(struct link_request *request, struct rtattr *attr)
{
    attr->rta_len = (unsigned char *)request + request->header.nlmsg_len - (unsigned char *)attr;
}

static ssize_t receive(int fd, void *buffer, size_t capacity)
{
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    check(poll(&ready, 1, 3000) == 1 && (ready.revents & POLLIN), "receive timeout");
    return recv(fd, buffer, capacity, 0);
}

static int request(int fd, struct link_request *query, void *response, size_t capacity)
{
    static unsigned sequence;
    query->header.nlmsg_seq = ++sequence;
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    check(sendto(fd, query, query->header.nlmsg_len, 0, (struct sockaddr *)&kernel,
                 sizeof(kernel)) == (ssize_t)query->header.nlmsg_len, "send route request");
    unsigned char bytes[8192];
    int count = (int)receive(fd, bytes, sizeof(bytes));
    for (struct nlmsghdr *message = (void *)bytes; NLMSG_OK(message, count);
         message = NLMSG_NEXT(message, count)) {
        if (message->nlmsg_seq != sequence) continue;
        if (message->nlmsg_type == NLMSG_ERROR)
            return ((const struct nlmsgerr *)NLMSG_DATA(message))->error;
        check(response && message->nlmsg_len <= capacity, "route response");
        memcpy(response, message, message->nlmsg_len);
        return 0;
    }
    check(false, "missing route response");
    return -EIO;
}

static int create_pair(int fd, const char *left, const char *right, int peer_ns)
{
    struct link_request query = link_request(RTM_NEWLINK, NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL, 0);
    if (left) attribute(&query, IFLA_IFNAME, left, strlen(left) + 1);
    struct rtattr *info = attribute(&query, IFLA_LINKINFO, NULL, 0);
    attribute(&query, IFLA_INFO_KIND, "veth", sizeof("veth"));
    if (right) {
        struct rtattr *data = attribute(&query, IFLA_INFO_DATA, NULL, 0);
        struct rtattr *peer = attribute(&query, VETH_INFO_PEER, NULL, 0);
        struct ifinfomsg header = {0};
        memcpy((unsigned char *)&query + query.header.nlmsg_len, &header, sizeof(header));
        query.header.nlmsg_len += sizeof(header);
        attribute(&query, IFLA_IFNAME, right, strlen(right) + 1);
        if (peer_ns >= 0) attribute(&query, IFLA_NET_NS_FD, &peer_ns, sizeof(peer_ns));
        end_attribute(&query, peer);
        end_attribute(&query, data);
    }
    end_attribute(&query, info);
    return request(fd, &query, NULL, 0);
}

static int get_link(int fd, const char *name, struct link_request *reply)
{
    struct link_request query = link_request(RTM_GETLINK, 0, 0);
    attribute(&query, IFLA_IFNAME, name, strlen(name) + 1);
    return request(fd, &query, reply, sizeof(*reply));
}

static const struct rtattr *link_attribute(const struct link_request *link, unsigned type)
{
    int remaining = IFLA_PAYLOAD(&link->header);
    for (struct rtattr *attr = IFLA_RTA(&link->link); RTA_OK(attr, remaining);
         attr = RTA_NEXT(attr, remaining))
        if ((attr->rta_type & NLA_TYPE_MASK) == type) return attr;
    return NULL;
}

static void link_event(int fd, unsigned type, unsigned index)
{
    for (unsigned attempts = 0; attempts < 12; ++attempts) {
        unsigned char bytes[8192];
        int length = (int)receive(fd, bytes, sizeof(bytes));
        for (struct nlmsghdr *message = (void *)bytes; NLMSG_OK(message, length);
             message = NLMSG_NEXT(message, length))
            if (message->nlmsg_type == type &&
                ((struct ifinfomsg *)NLMSG_DATA(message))->ifi_index == (int)index)
                return;
    }
    check(false, "missing multicast link notification");
}

static void configure(int fd, unsigned index, int ns, unsigned flags, unsigned change)
{
    struct link_request query = link_request(RTM_NEWLINK, NLM_F_ACK, index);
    query.link.ifi_flags = flags;
    query.link.ifi_change = change;
    if (ns >= 0) attribute(&query, IFLA_NET_NS_FD, &ns, sizeof(ns));
    check(request(fd, &query, NULL, 0) == 0, "configure veth");
}

static void add_address(int fd, unsigned index, unsigned family, const char *ip)
{
    struct link_request query = link_request(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK, 0);
    struct ifaddrmsg address = {.ifa_family = family, .ifa_index = index,
                                .ifa_prefixlen = family == AF_INET ? 24 : 64,
                                .ifa_flags = family == AF_INET6 ? IFA_F_NODAD : 0};
    memcpy(&query.link, &address, sizeof(address));
    query.header.nlmsg_len = NLMSG_LENGTH(sizeof(address));
    unsigned char bytes[16];
    check(inet_pton(family, ip, bytes) == 1, "parse test address");
    attribute(&query, IFA_LOCAL, bytes, family == AF_INET ? 4 : 16);
    attribute(&query, IFA_ADDRESS, bytes, family == AF_INET ? 4 : 16);
    check(request(fd, &query, NULL, 0) == 0, "assign IP address");
}

static void packet_roundtrip(unsigned left, int other_ns, int initial_ns, unsigned right)
{
    const uint16_t protocol = htons(0x88b5);
    int first = socket(AF_PACKET, SOCK_DGRAM, protocol);
    check(first >= 0, "open first packet socket");
    struct sockaddr_ll address = {.sll_family = AF_PACKET, .sll_protocol = protocol, .sll_ifindex = left};
    check(bind(first, (void *)&address, sizeof(address)) == 0, "bind first packet socket");
    check(setns(other_ns, CLONE_NEWNET) == 0, "enter second network");
    int second = socket(AF_PACKET, SOCK_DGRAM, protocol);
    address.sll_ifindex = right;
    check(second >= 0 && bind(second, (void *)&address, sizeof(address)) == 0, "bind second packet socket");
    check(setns(initial_ns, CLONE_NEWNET) == 0, "return to initial network");
    address.sll_ifindex = left;
    address.sll_halen = ETH_ALEN;
    memset(address.sll_addr, 0xff, ETH_ALEN);
    static const char payload[] = "veth Ethernet";
    char bytes[64];
    check(sendto(first, payload, sizeof(payload), 0, (void *)&address, sizeof(address)) ==
          sizeof(payload), "send packet into retained peer network");
    ssize_t size = receive(second, bytes, sizeof(bytes));
    check(size >= (ssize_t)sizeof(payload) && !memcmp(bytes, payload, sizeof(payload)), "receive peer Ethernet payload");
    address.sll_ifindex = right;
    check(sendto(second, payload, sizeof(payload), 0, (void *)&address, sizeof(address)) ==
          sizeof(payload), "send Ethernet reply using retained namespace");
    size = receive(first, bytes, sizeof(bytes));
    check(size >= (ssize_t)sizeof(payload) && !memcmp(bytes, payload, sizeof(payload)), "receive Ethernet reply");
    close(first);
    close(second);
}

static void ip_roundtrip(unsigned family, const char *peer, int other_ns, int initial_ns, bool tcp)
{
    struct sockaddr_storage destination = {0};
    socklen_t length;
    if (family == AF_INET) {
        struct sockaddr_in *ip = (void *)&destination;
        ip->sin_family = AF_INET;
        ip->sin_port = htons(24000);
        length = sizeof(*ip);
        check(inet_pton(family, peer, &ip->sin_addr) == 1, "parse IPv4 destination");
    } else {
        struct sockaddr_in6 *ip = (void *)&destination;
        ip->sin6_family = AF_INET6;
        ip->sin6_port = htons(24000);
        length = sizeof(*ip);
        check(inet_pton(family, peer, &ip->sin6_addr) == 1, "parse IPv6 destination");
    }
    check(setns(other_ns, CLONE_NEWNET) == 0, "enter server network");
    int server = socket(family, tcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    check(server >= 0 && bind(server, (void *)&destination, length) == 0, "bind peer transport");
    if (tcp) check(listen(server, 4) == 0, "listen on veth");
    check(setns(initial_ns, CLONE_NEWNET) == 0, "return to client network");
    int client = socket(family, tcp ? SOCK_STREAM | SOCK_NONBLOCK : SOCK_DGRAM, 0);
    check(client >= 0, "open client transport");
    if (tcp) {
        int rc = connect(client, (void *)&destination, length);
        check(rc == 0 || errno == EINPROGRESS, "connect across veth");
        struct pollfd pending = {.fd = server, .events = POLLIN};
        check(poll(&pending, 1, 3000) == 1 && (pending.revents & POLLIN), "peer accept timeout");
        int accepted = accept(server, NULL, NULL);
        check(accepted >= 0, "accept across veth");
        close(server);
        server = accepted;
    }
    static const char payload[] = "veth IP transport";
    ssize_t sent = tcp ? send(client, payload, sizeof(payload), 0) :
        sendto(client, payload, sizeof(payload), 0, (void *)&destination, length);
    check(sent == sizeof(payload), "send transport payload");
    char bytes[64];
    struct pollfd pending = {.fd = server, .events = POLLIN};
    check(poll(&pending, 1, 3000) == 1 && (pending.revents & POLLIN), "peer transport timeout");
    struct sockaddr_storage sender;
    length = sizeof(sender);
    ssize_t got = recvfrom(server, bytes, sizeof(bytes), 0, (void *)&sender, &length);
    check(got == sizeof(payload) && !memcmp(bytes, payload, sizeof(payload)), "receive transport payload");
    sent = tcp ? send(server, payload, sizeof(payload), 0) :
        sendto(server, payload, sizeof(payload), 0, (void *)&sender, length);
    check(sent == sizeof(payload), "send transport reply");
    check(receive(client, bytes, sizeof(bytes)) == sizeof(payload) &&
          !memcmp(bytes, payload, sizeof(payload)), "receive transport reply");
    close(client);
    close(server);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (getpid() == 1) {
        check(mount("proc", "/proc", "proc", 0, NULL) == 0, "mount procfs");
        int module = open("/veth.ko", O_RDONLY);
        if (module >= 0) {
            check(syscall(SYS_finit_module, module, "", 0) == 0, "load Linux veth driver");
            close(module);
        }
    }
    int initial = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    check(initial >= 0, "open initial namespace");
    int first = route_socket(0), first_events = route_socket(RTMGRP_LINK);
    check(unshare(CLONE_NEWNET) == 0, "create peer namespace");
    int other = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC);
    check(other >= 0, "open peer namespace");
    int second = route_socket(0), second_events = route_socket(RTMGRP_LINK);
    check(setns(initial, CLONE_NEWNET) == 0, "rejoin initial namespace");

    struct link_request link;
    check(create_pair(first, "veth-left", "lo", other) == -EEXIST, "peer-name collision");
    check(get_link(first, "veth-left", &link) == -ENODEV, "failed creation published no endpoint");
    int plain = open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    check(plain >= 0, "open ordinary descriptor");
    check(create_pair(first, "veth-left", "veth-right", plain) == -EINVAL, "reject non-namespace FD");
    close(plain);
    check(create_pair(first, "veth-left", "veth-right", other) == 0, "create cross-namespace pair");
    check(get_link(first, "veth-right", &link) == -ENODEV, "peer link is namespace-local");
    check(get_link(first, "veth-left", &link) == 0, "lookup first link by name");
    unsigned left = link.link.ifi_index;
    const struct rtattr *peer = link_attribute(&link, IFLA_LINK);
    check(peer && RTA_PAYLOAD(peer) == sizeof(unsigned), "peer link index attribute");
    unsigned right;
    memcpy(&right, RTA_DATA(peer), sizeof(right));
    check(link_attribute(&link, IFLA_LINKINFO) && !(link.link.ifi_flags & IFF_UP), "new veth link metadata");
    check(get_link(second, "veth-right", &link) == 0 && link.link.ifi_index == (int)right, "lookup retained namespace link");
    link_event(first_events, RTM_NEWLINK, left);
    link_event(second_events, RTM_NEWLINK, right);

    configure(first, left, -1, IFF_UP, IFF_UP);
    configure(second, right, -1, IFF_UP, IFF_UP);
    add_address(first, left, AF_INET, "192.0.2.1");
    add_address(second, right, AF_INET, "192.0.2.2");
    add_address(first, left, AF_INET6, "2001:db8:2::1");
    add_address(second, right, AF_INET6, "2001:db8:2::2");
    packet_roundtrip(left, other, initial, right);
    puts("veth AF_PACKET passed");
    ip_roundtrip(AF_INET, "192.0.2.2", other, initial, false);
    ip_roundtrip(AF_INET, "192.0.2.2", other, initial, true);
    puts("veth IPv4 UDP and TCP passed");
    ip_roundtrip(AF_INET6, "2001:db8:2::2", other, initial, false);
    ip_roundtrip(AF_INET6, "2001:db8:2::2", other, initial, true);
    puts("veth IPv6 UDP and TCP passed");
    check(get_link(first, "veth-left", &link) == 0, "query live link statistics");
    const struct rtattr *stats = link_attribute(&link, IFLA_STATS64);
    uint64_t packets[2];
    check(stats && RTA_PAYLOAD(stats) >= sizeof(packets), "veth stats attribute");
    memcpy(packets, RTA_DATA(stats), sizeof(packets));
    check(packets[0] >= 5 && packets[1] >= 5, "veth traffic counters");
    struct link_request deletion = link_request(RTM_DELLINK, NLM_F_ACK, left);
    check(request(first, &deletion, NULL, 0) == 0, "delete endpoint");
    link_event(first_events, RTM_DELLINK, left);
    link_event(second_events, RTM_DELLINK, right);
    check(get_link(second, "veth-right", &link) == -ENODEV, "peer disappears after deletion");

    check(create_pair(first, "veth-left", "veth-right", -1) == 0, "create local pair");
    check(get_link(first, "veth-right", &link) == 0, "find endpoint before move");
    configure(first, link.link.ifi_index, other, 0, 0);
    check(get_link(first, "veth-right", &link) == -ENODEV, "moved link leaves source");
    check(get_link(second, "veth-right", &link) == 0, "moved link enters target");
    close(second_events);
    close(second);
    close(other);
    bool removed = false;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        if (get_link(first, "veth-left", &link) == -ENODEV) { removed = true; break; }
        usleep(10000);
    }
    check(removed, "namespace destruction removes paired endpoints");
    close(first_events);
    close(first);
    close(initial);
    puts("veth Linux ABI checks passed");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}
