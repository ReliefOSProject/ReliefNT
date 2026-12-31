#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <net/net_namespace.h>
#include <linux/user_namespace.h>
#include <linux/filter.h>
#include "../../net/socket/packet.c"
#include "../../net/interface/socket.c"
static struct nsproxy namespaces;
static struct task_struct current = {.nsproxy = &namespaces};
static struct task_file description;
static uint32_t descriptor_flags;
static uint8_t sent[1514];
static uint32_t sent_length;
static unsigned allocations;
static int allocation_fail_after = -1;
static bool fail_fd;
static int64_t realtime_seconds = 123;
struct task_struct *sched_current_task(void) { return &current; }
void *kernel_malloc(size_t n)
{
    if (allocation_fail_after == 0) return NULL;
    if (allocation_fail_after > 0) --allocation_fail_after;
    void *p = calloc(1, n);
    if (p) ++allocations;
    return p;
}
void kernel_free(void *p)
{
    if (p) { assert(allocations); --allocations; free(p); }
}
int task_allocate_fd(struct task_struct *t, int minimum, struct task_file **f)
{ (void)t; (void)minimum; if (fail_fd) return -LINUX_EMFILE; *f = &description; return 3; }
struct task_file *task_file_for_fd(struct task_struct *t, int fd)
{ (void)t; return fd == 3 ? &description : NULL; }
int task_fd_set_descriptor_flags(struct task_struct *task, int fd, uint32_t flags)
{
    assert(task == &current && fd == 3);
    descriptor_flags = flags;
    return 0;
}
bool user_range_ok(uint64_t p, uint64_t n) { return p >= 4096 && n < 65536; }
bool user_range_writable(uint64_t p, uint64_t n) { return user_range_ok(p,n); }
uint64_t time_ticks(void) { return 1; }
int time_clock_get(int clock, struct linux_timespec *value)
{ assert(clock == LINUX_CLOCK_REALTIME); *value = (struct linux_timespec){realtime_seconds, 456789000}; return 0; }
void sched_sleep_current_until(uint64_t deadline) { (void)deadline; }
void net_poll_packets(void) {}
void kernel_poll_readiness_notify(void) {}
uint32_t net_ipv6_addresses(struct net *ns, struct net_ipv6_address *out, uint32_t capacity)
{ (void)ns; (void)out; (void)capacity; return 0; }
int net_ipv6_multicast_change(struct net *ns, const struct in6_addr *address, uint32_t index, int delta)
{ (void)ns; (void)address; (void)index; (void)delta; return 0; }
int net_ipv6_route(struct net *ns, const struct in6_addr *destination, uint32_t scope,
                   const struct in6_addr *source, struct net_ipv6_path *path)
{ (void)ns; (void)destination; (void)scope; (void)source; (void)path; return -LINUX_ENETUNREACH; }
int net_ipv6_output(struct net *ns, const struct net_ipv6_path *path, uint8_t protocol,
                    const void *data, uint32_t length, int hops, uint32_t flow,
                    bool dont_fragment, bool multicast_loop)
{ (void)ns; (void)path; (void)protocol; (void)data; (void)length; (void)hops; (void)flow;
  (void)dont_fragment; (void)multicast_loop; return -LINUX_ENETUNREACH; }
uint16_t net_ipv6_checksum(const struct in6_addr *source, const struct in6_addr *destination,
                          uint8_t protocol, const void *data, uint32_t length)
{ (void)source; (void)destination; (void)protocol; (void)data; (void)length; return 0; }
bool net_interface_ready(void) { return true; }
const uint8_t *e1000_mac(void) { static const uint8_t mac[6] = {2,3,4,5,6,7}; return mac; }
int e1000_send(const void *p, uint32_t n) { assert(n <= sizeof(sent)); memcpy(sent,p,n); sent_length=n; return 0; }
int net_get_config(struct reliefos_net_config *c) { *c=(struct reliefos_net_config){0}; return 0; }
int net_ipv4_send_raw(uint32_t d, uint32_t s, uint8_t p, bool h, const void *b, uint32_t n)
{ (void)d; (void)s; (void)p; (void)h; (void)b; return n; }
bool net_interface_exists(struct net *ns, uint32_t index) { return index == 1 || (!ns && index >= 2 && index <= 3); }
bool net_interface_is_ready(struct net *ns, uint32_t index) { return net_interface_exists(ns, index) && (ns ? ns->loopback.up : index >= 2); }
uint32_t net_interface_index(struct net *ns, const char *name)
{ return !strcmp(name,"lo") ? 1 : ns ? 0 : !strcmp(name,"eth0") ? 2 : !strcmp(name,"eth1") ? 3 : 0; }
bool net_interface_name(struct net *ns, uint32_t index, char out[16])
{ if (!net_interface_exists(ns, index)) return false; strcpy(out,index == 1 ? "lo" : index == 2 ? "eth0" : "eth1"); return true; }
uint32_t net_interface_for_ipv4(struct net *ns, uint32_t ip) { return (ip >> 24) == 127 ? 1 : 0; }
int net_ipv4_route_lookup(struct net *ns, uint32_t destination,
                          uint32_t source, uint32_t scope, struct net_ipv4_path *path)
{
    (void)ns;
    (void)destination;
    (void)source;
    (void)scope;
    (void)path;
    return -LINUX_ENETUNREACH;
}
uint32_t netdev_next(uint32_t after) { return after < 2 ? 2 : after == 2 ? 3 : 0; }
uint32_t net_interface_next(struct net *ns, uint32_t after)
{ return after < NET_IF_LOOPBACK ? NET_IF_LOOPBACK : ns ? 0 : netdev_next(after); }
const uint8_t *netdev_mac(uint32_t index)
{ static const uint8_t macs[2][6] = {{2,3,4,5,6,7},{2,3,4,5,6,8}}; return macs[index == 3]; }
static uint32_t sent_interface;
int netdev_send(uint32_t index, const void *data, uint32_t length)
{ sent_interface = index; return e1000_send(data, length); }
int net_ipv4_send_raw_on(struct net *ns, uint32_t index, uint32_t d, uint32_t s, uint8_t p,
                          bool h, const void *data, uint32_t length)
{ (void)index; if (ns) return -LINUX_ENETUNREACH; return net_ipv4_send_raw(d,s,p,h,data,length); }

static void test_packet_namespace_owner(void)
{
    struct task_struct saved = current;
    unsigned baseline = allocations;
    struct user_namespace *owner, *sibling;
    struct net *ns;
    assert(!user_namespace_create(&current, &owner));
    assert(!user_namespace_create(&current, &sibling));
    assert(!IS_ERR(ns = copy_net_ns(CLONE_NEWNET, owner, NULL)));
    const int families[] = {AF_INET, AF_INET6, AF_PACKET};
    for (unsigned i = 0; i < sizeof(families) / sizeof(families[0]); ++i) {
        current.user_ns = owner;
        current.nsproxy->net_ns = ns;
        current.cap_effective = 1ULL << CAP_NET_RAW;
        unsigned before = allocations;
        allocation_fail_after = 0;
        assert(syscall_packet(__NR_socket, families[i], SOCK_RAW, 1, 0, 0, 0) == -LINUX_ENOMEM);
        allocation_fail_after = -1;
        assert(allocations == before && refcount_read(&ns->ns.count) == 1);
        fail_fd = true;
        assert(syscall_packet(__NR_socket, families[i], SOCK_RAW, 1, 0, 0, 0) == -LINUX_EMFILE);
        fail_fd = false;
        assert(allocations == before && refcount_read(&ns->ns.count) == 1);
        assert(syscall_packet(__NR_socket, families[i], SOCK_RAW, 1, 0, 0, 0) == 3);
        assert(task_packet_namespace(&description) == ns && refcount_read(&ns->ns.count) == 2);
        task_packet_release(&description);
        assert(refcount_read(&ns->ns.count) == 1 && allocations == before);
        current.user_ns = sibling;
        assert(syscall_packet(__NR_socket, families[i], SOCK_RAW, 1, 0, 0, 0) == -LINUX_EPERM);
        current.user_ns = owner;
        current.cap_effective = 0;
        assert(syscall_packet(__NR_socket, families[i], SOCK_RAW, 1, 0, 0, 0) == -LINUX_EPERM);
        current.cap_effective = 1ULL << CAP_NET_RAW;
        current.nsproxy->net_ns = NULL;
        assert(syscall_packet(__NR_socket, families[i], SOCK_RAW, 1, 0, 0, 0) == -LINUX_EPERM);
    }
    const uint32_t allowed_groups[] = {1000, 1000};
    current.nsproxy->net_ns = ns;
    current.user_ns = owner;
    current.egid = 1000;
    assert(syscall_packet(__NR_socket, AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6, 0, 0, 0) == -LINUX_EACCES);
    ns->ipv4.ping_group_range.range[0] = KGIDT_INIT(allowed_groups[0]);
    ns->ipv4.ping_group_range.range[1] = KGIDT_INIT(allowed_groups[1]);
    current.cap_effective = 0;
    assert(syscall_packet(__NR_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP, 0, 0, 0) == 3);
    assert(task_packet_namespace(&description) == ns);
    task_packet_release(&description);
    assert(syscall_packet(__NR_socket, AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6, 0, 0, 0) == 3);
    assert(task_packet_namespace(&description) == ns);
    task_packet_release(&description);
    current.nsproxy->net_ns = NULL;
    assert(syscall_packet(__NR_socket, AF_INET, SOCK_DGRAM, IPPROTO_ICMP, 0, 0, 0) == -LINUX_EACCES);
    assert(refcount_read(&ns->ns.count) == 1);
    current.nsproxy->net_ns = NULL;
    current = saved;
    put_net(ns);
    put_user_ns(owner);
    put_user_ns(sibling);
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS raw/AF_PACKET owner CAP_NET_RAW, ENOMEM/EMFILE and namespace release");
}

static void test_packet_creating_network(int family)
{
    struct task_struct saved = current;
    unsigned baseline = allocations;
    struct net *spaces[2];
    struct task_file endpoints[3];
    current.cap_effective = 1ULL << CAP_NET_RAW;
    for (unsigned i = 0; i < 3; ++i) {
        if (i < 2) {
            assert(!IS_ERR(spaces[i] = copy_net_ns(CLONE_NEWNET, NULL, NULL)));
            spaces[i]->loopback.up = true;
        }
        current.nsproxy->net_ns = i < 2 ? spaces[i] : NULL;
        assert(syscall_packet(__NR_socket, family, SOCK_RAW | SOCK_NONBLOCK,
                               family == AF_PACKET ? 8 : 1, 0, 0, 0) == 3);
        endpoints[i] = description;
        assert(task_packet_namespace(&endpoints[i]) == current.nsproxy->net_ns);
    }
    uint8_t frame[42] = {0};
    frame[12] = 8;
    frame[14] = 0x45;
    frame[17] = 28;
    frame[23] = 1;
    frame[26] = frame[30] = 127;
    frame[29] = frame[33] = 1;
    frame[34] = 8;
    current.nsproxy->net_ns = NULL;
    net_packet_input(frame, sizeof(frame));
    assert(!task_packet_available(&endpoints[0]) && !task_packet_available(&endpoints[1]));
    assert(task_packet_available(&endpoints[2]) == (int)(family == AF_PACKET ? 42 : 28));
    uint8_t received[64];
    assert(task_packet_recv(&endpoints[2], received, sizeof(received), 0, 0, 0) > 0);
    for (unsigned i = 0; i < 2; ++i) {
        description = endpoints[i];
        current.nsproxy->net_ns = spaces[1 - i];
        const char physical[] = "eth0", loopback[] = "lo";
        assert(syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_BINDTODEVICE,
                              (uintptr_t)physical, sizeof(physical), 0) == -LINUX_ENODEV);
        assert(!syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_BINDTODEVICE,
                               (uintptr_t)loopback, sizeof(loopback), 0));
        assert(packet_of(&description)->ifindex == 1);
        net_packet_device_detached(1);
        assert(!packet_of(&description)->error);
        allocation_fail_after = 0;
        net_packet_input_on(spaces[i], 1, frame, sizeof(frame));
        allocation_fail_after = -1;
        assert(!task_packet_available(&description) && refcount_read(&spaces[i]->ns.count) == 2);
        net_packet_input_on(spaces[i], 1, frame, sizeof(frame));
        assert(task_packet_available(&description) == (int)(family == AF_PACKET ? 42 : 28));
        assert(!task_packet_available(&endpoints[1 - i]) && !task_packet_available(&endpoints[2]));
        assert(task_packet_recv(&description, received, sizeof(received), 0, 0, 0) > 0);
        assert(!task_packet_available(&description));
        if (family == AF_PACKET) {
            struct sockaddr_ll destination = {.sll_family = AF_PACKET, .sll_ifindex = 1};
            assert(task_packet_send(&description, frame, sizeof(frame), 0,
                                     (uintptr_t)&destination, sizeof(destination)) == -LINUX_EOPNOTSUPP);
        } else {
            struct sockaddr_in destination = {.sin_family = AF_INET,
                .sin_addr.s_addr = __builtin_bswap32(0x7f000001)};
            assert(task_packet_send(&description, "raw", 3, 0,
                                     (uintptr_t)&destination, sizeof(destination)) == -LINUX_ENETUNREACH);
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        net_packet_input_on(spaces[i], 1, frame, sizeof(frame));
        assert(task_packet_available(&endpoints[i]) > 0);
        put_net(spaces[i]);
        task_packet_release(&endpoints[i]);
    }
    task_packet_release(&endpoints[2]);
    current.nsproxy->net_ns = NULL;
    current = saved;
    net_namespace_reap();
    assert(allocations == baseline);
    puts("PASS IPv4 raw/AF_PACKET creating-net ingress, OFD device scope, detach and queued release");
}

/** @brief Exercise the LLDP socket's zero-protocol bind and multicast setup. */
static void test_lldp_socket(void)
{
    struct task_struct saved = current;
    current.cap_effective = 1ULL << CAP_NET_RAW;
    assert(syscall_packet(__NR_socket, AF_PACKET, SOCK_RAW | SOCK_NONBLOCK,
                          __builtin_bswap16(0x88cc), 0, 0, 0) == 3);
    struct sockaddr_ll address = {.sll_family = AF_PACKET, .sll_ifindex = 2};
    assert(!syscall_packet(__NR_bind, 3, (uintptr_t)&address, sizeof(address), 0, 0, 0));
    assert(packet_of(&description)->protocol == __builtin_bswap16(0x88cc));
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x88cc, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, 24),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog filter = {.len = 4, .filter = code};
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_ATTACH_FILTER,
                          (uintptr_t)&filter, sizeof(filter), 0));
    struct packet_mreq group = {.mr_ifindex = 2, .mr_type = PACKET_MR_MULTICAST,
        .mr_alen = 6, .mr_address = {1, 0x80, 0xc2, 0, 0, 0x0e}};
    uint8_t frame[32] = {1, 0x80, 0xc2, 0, 0, 0x0e};
    frame[12] = 0x88;
    frame[13] = 0xcc;
    net_packet_input_on(NULL, 2, frame, sizeof(frame));
    assert(!task_packet_available(&description));
    allocation_fail_after = 0;
    assert(syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                          (uintptr_t)&group, sizeof(group), 0) == -LINUX_ENOBUFS);
    allocation_fail_after = -1;
    assert(!packet_of(&description)->memberships);
    group.mr_ifindex = 9;
    assert(syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                          (uintptr_t)&group, sizeof(group), 0) == -LINUX_ENODEV);
    group.mr_ifindex = 2;
    group.mr_alen = 5;
    assert(syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                          (uintptr_t)&group, sizeof(group), 0) == -LINUX_EINVAL);
    group.mr_alen = 6;
    for (unsigned i = 0; i < 2; ++i)
        assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                              (uintptr_t)&group, sizeof(group), 0));
    assert(packet_of(&description)->memberships->references == 2);
    allocation_fail_after = 0;
    assert(syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_ATTACH_FILTER,
                          (uintptr_t)&filter, sizeof(filter), 0) == -LINUX_ENOMEM);
    allocation_fail_after = -1;
    code[3].code = 0xffff;
    assert(syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_ATTACH_FILTER,
                          (uintptr_t)&filter, sizeof(filter), 0) == -LINUX_EINVAL);
    net_packet_input_on(NULL, 3, frame, sizeof(frame));
    frame[5] = 3;
    net_packet_input_on(NULL, 2, frame, sizeof(frame));
    assert(!task_packet_available(&description));
    frame[5] = 0x0e;
    net_packet_input_on(NULL, 2, frame, sizeof(frame));
    assert(task_packet_available(&description) == 24);
    uint8_t received[32];
    assert(task_packet_recv(&description, received, sizeof(received), 0, 0, 0) == 24);
    assert(!memcmp(frame, received, 24));
    struct task_file subscriber = description;
    assert(syscall_packet(__NR_socket, AF_PACKET, SOCK_RAW | SOCK_NONBLOCK,
                          __builtin_bswap16(3), 0, 0, 0) == 3);
    struct task_file observer = description;
    description = subscriber;
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_DROP_MEMBERSHIP,
                          (uintptr_t)&group, sizeof(group), 0));
    net_packet_input_on(NULL, 2, frame, sizeof(frame));
    assert(task_packet_recv(&description, received, sizeof(received), 0, 0, 0) == 24);
    assert(task_packet_recv(&observer, received, sizeof(received), 0, 0, 0) == 32);
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_DROP_MEMBERSHIP,
                          (uintptr_t)&group, sizeof(group), 0));
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_DROP_MEMBERSHIP,
                          (uintptr_t)&group, sizeof(group), 0));
    net_packet_input_on(NULL, 2, frame, sizeof(frame));
    assert(!task_packet_available(&observer) && !task_packet_available(&description));
    assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                          (uintptr_t)&group, sizeof(group), 0));
    task_packet_release(&description);
    net_packet_input_on(NULL, 2, frame, sizeof(frame));
    assert(!task_packet_available(&observer));
    task_packet_release(&observer);
    net_namespace_reap();
    assert(!allocations);
    current.nsproxy->net_ns = NULL;
    current = saved;
    puts("PASS LLDP zero-protocol bind, classic BPF and multicast socket initialization");
}

/** @brief Verify packet timestamp/auxdata snapshots, truncation and detach cleanup. */
static void test_packet_metadata(void)
{
    struct task_struct saved = current;
    current.cap_effective = 1ULL << CAP_NET_RAW;
    for (unsigned raw = 0; raw < 2; ++raw) {
        assert(syscall_packet(__NR_socket, AF_PACKET, (raw ? SOCK_RAW : SOCK_DGRAM) | SOCK_NONBLOCK,
                              __builtin_bswap16(0x0800), 0, 0, 0) == 3);
        int enabled = 1;
        int priority = 7;
        assert(!syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_PRIORITY,
                              (uintptr_t)&priority, sizeof(priority), 0));
        current.cap_effective = 0;
        priority = 8;
        assert(syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_PRIORITY,
                              (uintptr_t)&priority, sizeof(priority), 0) == -LINUX_EPERM);
        assert(packet_of(&description)->priority == 7);
        current.cap_effective = 1ULL << CAP_NET_RAW;
        assert(!syscall_packet(__NR_setsockopt, 3, SOL_SOCKET, SO_TIMESTAMP_NEW,
                              (uintptr_t)&enabled, sizeof(enabled), 0));
        assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_AUXDATA,
                              (uintptr_t)&enabled, sizeof(enabled), 0));
        int queried = 0;
        uint32_t length = sizeof(queried);
        assert(!syscall_packet(__NR_getsockopt, 3, SOL_PACKET, PACKET_AUXDATA,
                              (uintptr_t)&queried, (uintptr_t)&length, 0));
        assert(queried == 1 && length == sizeof(queried));
        uint8_t frame[42] = {255, 255, 255, 255, 255, 255};
        frame[12] = 8;
        realtime_seconds = 123;
        net_packet_input_on(NULL, 2, frame, sizeof(frame));
        realtime_seconds = 321;
        struct net_udp_rx_info info = {0};
        uint8_t received[16];
        for (unsigned peek = 0; peek < 2; ++peek) {
            assert(task_packet_recv_ex(&description, received, sizeof(received),
                MSG_TRUNC | (peek ? 0 : MSG_PEEK), NULL, NULL, &info) == (raw ? 42 : 28));
            assert(info.timestamp_option == SO_TIMESTAMP_NEW && info.timestamp.tv_sec == 123 &&
                   info.timestamp.tv_usec == 456789);
            assert(info.packet_auxdata && info.auxdata.tp_status == TP_STATUS_USER);
            assert(info.auxdata.tp_len == (raw ? 42u : 28u) && info.auxdata.tp_snaplen == info.auxdata.tp_len);
            assert(info.auxdata.tp_mac == 0 && info.auxdata.tp_net == (raw ? 14 : 0));
        }
        struct packet_mreq group = {.mr_ifindex = 2, .mr_type = PACKET_MR_MULTICAST,
            .mr_alen = 6, .mr_address = {1, 0x80, 0xc2, 0, 0, 0x0e}};
        assert(!syscall_packet(__NR_setsockopt, 3, SOL_PACKET, PACKET_ADD_MEMBERSHIP,
                              (uintptr_t)&group, sizeof(group), 0));
        net_packet_device_detached(2);
        assert(!packet_of(&description)->memberships);
        task_packet_release(&description);
    }
    realtime_seconds = 123;
    current.nsproxy->net_ns = NULL;
    current = saved;
    net_namespace_reap();
    assert(!allocations);
    puts("PASS RAW/DGRAM receive timestamp, PEEK, packet auxdata and detach cleanup");
}

int main(void)
{
    test_lldp_socket();
    test_packet_metadata();
    test_packet_namespace_owner();
    test_packet_creating_network(AF_INET);
    test_packet_creating_network(AF_PACKET);
    assert(syscall_packet(__NR_socket, AF_PACKET, SOCK_DGRAM, 8,0,0,0) == -LINUX_EPERM);
    current.cap_effective = 1ULL << CAP_NET_RAW;
    assert(syscall_packet(__NR_socket, AF_PACKET, SOCK_DGRAM|SOCK_NONBLOCK|SOCK_CLOEXEC, 8,0,0,0) == 3);
    assert(description.flags & TASK_FILE_FLAG_SOCKET);
    assert(description.flags & TASK_FILE_FLAG_SOCKET_INET);
    assert(descriptor_flags == RELIEFOS_FD_CLOEXEC);
    struct sockaddr_ll dest = {.sll_family=AF_PACKET,.sll_ifindex=2,.sll_protocol=8,.sll_halen=6,
        .sll_addr={255,255,255,255,255,255}};
    dest.sll_ifindex = 3;
    assert(syscall_packet(__NR_bind,3,(uintptr_t)&dest,sizeof(dest),0,0,0) == 0);
    const char second[] = "second link";
    assert(task_packet_send(&description,second,sizeof(second),0,(uintptr_t)&dest,sizeof(dest)) == sizeof(second));
    assert(sent_interface == 3 && !memcmp(sent+6,netdev_mac(3),6));
    net_packet_input_on(NULL,2,sent,sent_length);
    assert(task_packet_available(&description) == 0);
    net_packet_input_on(NULL,3,sent,sent_length);
    struct sockaddr_ll ingress; uint32_t ingress_length=sizeof(ingress); char second_out[sizeof(second)];
    assert(task_packet_recv(&description,second_out,sizeof(second_out),0,(uintptr_t)&ingress,(uintptr_t)&ingress_length) == sizeof(second));
    assert(ingress.sll_ifindex == 3 && !memcmp(second_out,second,sizeof(second)));
    dest.sll_ifindex = 2;
    assert(syscall_packet(__NR_bind,3,(uintptr_t)&dest,-1,0,0,0) == -LINUX_EINVAL);
    assert(syscall_packet(__NR_bind,3,(uintptr_t)&dest,sizeof(dest),0,0,0) == 0);
    const char data[]="packet regression";
    assert(task_packet_send(&description,data,sizeof(data),0,(uintptr_t)&dest,sizeof(dest)) == sizeof(data));
    assert(sent_length == 14+sizeof(data) && !memcmp(sent+14,data,sizeof(data)));
    assert(!memcmp(sent+6,e1000_mac(),6));
    net_packet_input(sent,sent_length);
    assert(task_packet_available(&description) == sizeof(data));
    char out[sizeof(data)]; struct sockaddr_ll source; uint32_t len=sizeof(source);
    assert(task_packet_recv(&description,out,2,MSG_PEEK|MSG_TRUNC,(uintptr_t)&source,(uintptr_t)&len) == sizeof(data));
    assert(len == sizeof(source) && source.sll_pkttype == PACKET_BROADCAST && source.sll_ifindex == 2);
    assert(task_packet_available(&description) == sizeof(data));
    assert(task_packet_recv(&description,out,sizeof(out),0,0,0) == sizeof(data));
    assert(!memcmp(out,data,sizeof(data)));
    assert(task_packet_recv(&description,out,sizeof(out),0,0,0) == -LINUX_EAGAIN);
    task_packet_release(&description);
    for (unsigned i=0;i<PACKET_LIMIT;i++) assert(!sockets[i]);
    puts("PASS real packet socket CAP_NET_RAW, descriptor flags, wire frame, receive/peek/trunc and release");
}

const uint8_t *net_interface_mac(struct net *ns, uint32_t index)
{ assert(!ns); return netdev_mac(index); }
int net_interface_transmit(struct net *ns, uint32_t index, const void *data, uint32_t length)
{ assert(!ns); return netdev_send(index, data, length); }

struct net_interface *net_interface_get(struct net *ns, uint32_t index)
{
    static struct net_interface ethernet = {.index = 2, .up = true};
    return !ns && index >= 2 ? &ethernet : NULL;
}
uint32_t net_interface_mtu(const struct net_interface *iface)
{ assert(iface); return 1500; }

bool net_interface_is_up(struct net *ns, uint32_t index)
{ return net_interface_is_ready(ns, index); }
