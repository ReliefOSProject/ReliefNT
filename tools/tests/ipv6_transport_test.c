/* Exercise the real UDP socket implementation with a deterministic IPv6 link. */
#define IPV6_TRANSPORT_FIXTURE 1
#define main ipv4_udp_regression_main
#include "udp_socket_test.c"
#undef main
#define sockets packet_sockets
#include "../../net/socket/packet.c"
#undef sockets
#include <linux/in6.h>
#include <reliefnt/net_ipv6.h>

void kernel_poll_readiness_notify(void) {}
void net_tcp6_proc_emit(struct net_namespace *ns, struct text_stream *stream) { (void)ns; (void)stream; }
void net_tcp6_error_on(struct net_namespace *ns, uint32_t index, const struct in6_addr *source,
                       const struct in6_addr *destination, uint16_t source_port,
                       uint16_t destination_port, int error, uint32_t mtu)
{ (void)ns; (void)index; (void)source; (void)destination; (void)source_port;
  (void)destination_port; (void)error; (void)mtu; abort(); }
static const struct in6_addr loop6 = {.s6_addr = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}};
uint32_t net_ipv6_addresses(struct net_namespace *ns, struct net_ipv6_address *out, uint32_t capacity)
{
    if (ns && !ns->loopback.config.local_ip) return 0;
    if (capacity) out[0] = (struct net_ipv6_address){.address = loop6, .ifindex = 1};
    return 1;
}
int net_ipv6_route(struct net_namespace *ns, const struct in6_addr *destination, uint32_t scope,
                   const struct in6_addr *bound, struct net_ipv6_path *path)
{
    if (!net_interface_is_ready(ns, NET_IF_LOOPBACK)) return -LINUX_ENETDOWN;
    if (memcmp(destination, &loop6, sizeof(loop6)) || (scope && scope != 1)) return -LINUX_ENETUNREACH;
    *path = (struct net_ipv6_path){.source = udp6_any(bound) ? loop6 : *bound,
        .destination = *destination, .ifindex = 1, .mtu = 65536};
    return 0;
}
uint16_t net_ipv6_checksum(const struct in6_addr *source, const struct in6_addr *destination,
                           uint8_t protocol, const void *data, uint32_t length)
{
    uint32_t sum = 0;
    const uint8_t *parts[] = {source->s6_addr, destination->s6_addr, data};
    uint32_t lengths[] = {16, 16, length};
    for (unsigned p = 0; p < 3; ++p)
        for (uint32_t i = 0; i < lengths[p]; i += 2)
            sum += (uint32_t)parts[p][i] * 256 + (i + 1 < lengths[p] ? parts[p][i + 1] : 0);
    sum += (length >> 16) + (length & 0xffff) + protocol;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}
int net_ipv6_output(struct net_namespace *ns, const struct net_ipv6_path *path, uint8_t protocol,
                    const void *data, uint32_t length, int hops, uint32_t flowinfo, bool dont_fragment,
                    bool multicast_loop)
{
    const uint8_t *p = data;
    (void)flowinfo; (void)dont_fragment; (void)multicast_loop;
    assert(!net_ipv6_checksum(&path->source, &path->destination, protocol, data, length));
    if (protocol == 17) {
        assert(length >= 8);
        assert(net_udp6_input(ns, &path->source, &path->destination, (p[0] << 8) | p[1],
                              (p[2] << 8) | p[3], p + 8, length - 8, path->ifindex,
                              hops < 0 ? 64 : (uint8_t)hops));
    } else net_raw6_input(ns, &path->source, &path->destination, protocol, data, length,
                          path->ifindex, hops < 0 ? 64 : (uint8_t)hops);
    return (int)length;
}
int net_ipv6_multicast_change(struct net_namespace *ns, const struct in6_addr *address, uint32_t ifindex, int delta)
{ (void)ns; (void)address; (void)ifindex; (void)delta; return 0; }
bool net_interface_ready(void) { return true; }
const uint8_t *e1000_mac(void) { static uint8_t mac[6]; return mac; }
int e1000_send(const void *frame, uint32_t length) { (void)frame; return (int)length; }
int net_ipv4_send_raw(uint32_t destination, uint32_t source, uint8_t protocol,
                      bool hdrincl, const void *data, uint32_t length)
{ (void)destination; (void)source; (void)protocol; (void)hdrincl; (void)data; return (int)length; }

static void test_bind_scope(void)
{
    static const struct in6_addr addresses[] = {
        {0},
        {.s6_addr={0,0,0,0,0,0,0,0,0,0,255,255,0,0,0,0}},
        {.s6_addr={0,0,0,0,0,0,0,0,0,0,255,255,127,0,0,1}},
        {.s6_addr={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}},
    };
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(addresses[0]); ++i) {
        int fd = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM, 0, 0, 0);
        assert(fd >= 0);
        const char device[] = "lo";
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTODEVICE,
                     (uintptr_t)device, sizeof(device)));
        struct sockaddr_in6 address = {.sin6_family=AF_INET6,
            .sin6_addr=addresses[i],.sin6_scope_id=0xa5a5a5a5u};
        long result = call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0);
        printf("UDP unscoped bind case %u: %ld\n",i,result);
        fflush(stdout);
        assert(!result);
        struct sockaddr_in6 bound;
        uint32_t length = sizeof(bound);
        assert(!call(__NR_getsockname,fd,(uintptr_t)&bound,(uintptr_t)&length,0,0));
        assert(!bound.sin6_scope_id && udp_from_file(&files[fd])->ifindex == 1);
        task_udp_release(&files[fd]); files[fd].used=0;
    }
    current.cap_effective |= 1ULL << CAP_NET_RAW;
    for (unsigned i = 0; i < 2; ++i) {
        int raw = (int)syscall_packet(__NR_socket,AF_INET6,SOCK_RAW,IPPROTO_ICMPV6,0,0,0);
        assert(raw >= 0);
        struct sockaddr_in6 address = {.sin6_family=AF_INET6,
            .sin6_addr=i ? loop6 : (struct in6_addr){0},.sin6_scope_id=0xa5a5a5a5u};
        assert(!syscall_packet(__NR_bind,raw,(uintptr_t)&address,sizeof(address),0,0,0));
        struct sockaddr_in6 bound;
        uint32_t length = sizeof(bound);
        assert(!syscall_packet(__NR_getsockname,raw,(uintptr_t)&bound,(uintptr_t)&length,0,0,0));
        assert(!bound.sin6_scope_id);
        task_packet_release(&files[raw]); files[raw].used=0;
    }
    current.cap_effective &= ~(1ULL << CAP_NET_RAW);
    int fd = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM, 0, 0, 0);
    assert(fd >= 0);
    struct sockaddr_in6 address = {.sin6_family=AF_INET6,
        .sin6_addr={.s6_addr={0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,1}},
        .sin6_scope_id=0xa5a5a5a5u};
    assert(call(__NR_bind,fd,(uintptr_t)&address,sizeof(address),0,0) == -LINUX_ENODEV);
    address.sin6_scope_id=0;
    assert(call(__NR_bind,fd,(uintptr_t)&address,sizeof(address),0,0) == -LINUX_EINVAL);
    address.sin6_addr=loop6;
    assert(!call(__NR_bind,fd,(uintptr_t)&address,sizeof(address),0,0));
    task_udp_release(&files[fd]); files[fd].used=0;
}

static void test_udp6_namespace_bind(bool mapped)
{
    unsigned baseline = allocations;
    struct net_namespace *first, *second;
    assert(!net_namespace_create(NULL, &first));
    assert(!net_namespace_create(NULL, &second));
    enable_loopback(first);
    enable_loopback(second);
    current.net_ns = first;
    int a = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    int sender = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    int conflict = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    current.net_ns = second;
    int b = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    current.net_ns = NULL;
    int initial = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    assert(a >= 0 && b >= 0 && sender >= 0 && conflict >= 0 && initial >= 0);
    assert(first->references == 4 && second->references == 2);
    assert(task_udp_namespace(&files[a]) == first);
    struct sockaddr_in6 address = {.sin6_family = AF_INET6, .sin6_port = swap16(55111),
        .sin6_addr = mapped ? udp6_map(0x7f000001) : loop6};
    assert(!call(__NR_bind, a, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_bind, b, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_bind, initial, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(call(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRINUSE);
    current.net_ns = second;
    assert(task_udp_send(&files[sender], "scope6", 6, 0, (uintptr_t)&address, sizeof(address)) == 6);
    char data[16];
    assert(task_udp_recv(&files[b], data, sizeof(data), 0, 0, 0) == -LINUX_EAGAIN);
    assert(task_udp_recv(&files[initial], data, sizeof(data), 0, 0, 0) == -LINUX_EAGAIN);
    check_proc_socket("udp6", b, a);
    current.net_ns = first;
    check_proc_socket("udp6", a, b);
    struct sockaddr_in6 source;
    uint32_t size = sizeof(source);
    assert(task_udp_recv(&files[a], data, sizeof(data), 0, (uintptr_t)&source, (uintptr_t)&size) == 6);
    assert(!memcmp(data, "scope6", 6) && !memcmp(&source.sin6_addr, &address.sin6_addr, 16));
    first->loopback.up = false;
    uint64_t counted = first->udp_loopback_packets;
    assert(task_udp_send(&files[sender], "down", 4, 0, (uintptr_t)&address, sizeof(address)) == -LINUX_ENETDOWN);
    assert(!task_udp_available(&files[a]) && first->udp_loopback_packets == counted);
    first->loopback.up = true;
    const char physical[] = "eth0";
    assert(call(__NR_setsockopt, a, SOL_SOCKET, SO_BINDTODEVICE,
                (uintptr_t)physical, sizeof(physical)) == -LINUX_ENODEV);
    if (!mapped) {
        current.net_ns = NULL;
        uint8_t quote[48] = {0};
        quote[0] = 0x60;
        net_put_u16(quote + 4, 8);
        quote[6] = 17;
        memcpy(quote + 8, &loop6, 16);
        memcpy(quote + 24, &loop6, 16);
        net_put_u16(quote + 40, 55111);
        net_put_u16(quote + 42, 55112);
        net_put_u16(quote + 44, 8);
        net_ipv6_socket_error_on(first, NET_IF_LOOPBACK, quote, sizeof(quote), LINUX_ECONNREFUSED, 0);
        assert(udp_from_file(&files[a])->error == LINUX_ECONNREFUSED);
        assert(!udp_from_file(&files[b])->error && !udp_from_file(&files[initial])->error);
        udp_from_file(&files[a])->error = 0;
        net_ipv6_socket_error(quote, sizeof(quote), LINUX_EMSGSIZE, 1280);
        assert(udp_from_file(&files[initial])->error == LINUX_EMSGSIZE);
        assert(!udp_from_file(&files[a])->error && !udp_from_file(&files[b])->error);
        assert(net_udp6_input(second, &loop6, &loop6, 55112, 55111, "input6", 6, NET_IF_LOOPBACK, 64));
        assert(task_udp_recv(&files[b], data, sizeof(data), 0, 0, 0) == 6);
        assert(!memcmp(data, "input6", 6));
        assert(!task_udp_available(&files[a]));
    }
    current.net_ns = NULL;
    net_namespace_put(first);
    net_namespace_put(second);
    close_udp(sender);
    close_udp(conflict);
    assert(first->references == 1 && second->references == 1);
    close_udp(a);
    close_udp(b);
    close_udp(initial);
    assert(allocations == baseline);
    /* The initial-network legacy regression checks exact accounting below. */
    loopback_bytes = loopback_packets = 0;
    puts(mapped ? "PASS mapped UDP creating-net delivery, proc, down-lo and references" :
        "PASS IPv6 UDP creating-net delivery, proc, down-lo, ICMPv6 errors and references");
}

static void close_packet(int fd)
{
    task_packet_release(&files[fd]);
    files[fd].used = 0;
}

/** @brief Exercise bounded raw/ping error delivery without consuming ordinary data. */
static void test_packet6_error_queue(void)
{
    unsigned baseline = allocations;
    uint64_t capabilities = current.cap_effective;
    current.cap_effective |= 1ULL << CAP_NET_RAW;
    for (unsigned variant = 0; variant < 2; ++variant) {
        int fd = (int)syscall_packet(__NR_socket, AF_INET6,
            (variant ? SOCK_DGRAM : SOCK_RAW) | SOCK_NONBLOCK, IPPROTO_ICMPV6, 0, 0, 0);
        assert(fd >= 0);
        int enabled = 1;
        assert(!syscall_packet(__NR_setsockopt, fd, SOL_IPV6, IPV6_RECVERR,
            (uintptr_t)&enabled, sizeof(enabled), 0));
        int value = -1;
        uint32_t size = sizeof(value);
        assert(!syscall_packet(__NR_getsockopt, fd, SOL_IPV6, IPV6_RECVERR,
            (uintptr_t)&value, (uintptr_t)&size, 0));
        assert(value == 1 && size == sizeof(value));
        struct sockaddr_in6 address = {.sin6_family = AF_INET6,
            .sin6_addr = loop6, .sin6_port = swap16(55301)};
        assert(!syscall_packet(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0, 0));
        uint8_t quote[52] = {0x60};
        quote[6] = IPPROTO_ICMPV6;
        net_put_u16(quote + 4, 12);
        memcpy(quote + 8, &loop6, 16);
        memcpy(quote + 24, &loop6, 16);
        quote[40] = 128;
        net_put_u16(quote + 44, 55301);
        memcpy(quote + 48, "echo", 4);
        struct sock_extended_err error = {.ee_errno = LINUX_EHOSTUNREACH,
            .ee_origin = SO_EE_ORIGIN_ICMP6, .ee_type = 1, .ee_code = 3};
        struct sockaddr_storage offender = {0};
        struct sockaddr_in6 router = {.sin6_family = AF_INET6, .sin6_addr = loop6};
        memcpy(&offender, &router, sizeof(router));
        char bytes[16];
        struct sockaddr_in6 destination;
        struct net_udp_rx_info info;
        assert(task_packet_recv_ex(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE,
            &destination, &size, &info) == -LINUX_EAGAIN);
        if (variant) {
            net_put_u16(quote + 44, 55302);
            net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, &offender);
            assert(!(task_packet_poll(&files[fd], POLLIN) & POLLERR));
            net_put_u16(quote + 44, 55301);
        }
        struct net_namespace *other;
        assert(!net_namespace_create(NULL, &other));
        net_ipv6_socket_extended_error_on(other, 1, quote, sizeof(quote), &error, &offender);
        assert(!(task_packet_poll(&files[fd], POLLIN) & POLLERR));
        net_namespace_put(other);
        uint8_t reply[8] = {129, 0, 0, 0, 55301 >> 8, 55301 & 255};
        net_raw6_input(NULL, &loop6, &loop6, IPPROTO_ICMPV6, reply, sizeof(reply), 1, 64);
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, &offender);
        assert(task_packet_poll(&files[fd], POLLIN) == (POLLIN | POLLERR));
        assert(task_packet_recv_ex(&files[fd], bytes, 4, MSG_ERRQUEUE | MSG_PEEK | MSG_TRUNC,
            &destination, &size, &info) == 12);
        assert(!memcmp(bytes, quote + 40, 4));
        assert(info.error_queue && !info.ipv4 && info.extended.error.ee_errno == LINUX_EHOSTUNREACH);
        assert(info.extended.error.ee_origin == SO_EE_ORIGIN_ICMP6 &&
            info.extended.error.ee_type == 1 && info.extended.error.ee_code == 3);
        assert(!memcmp(&info.extended.offender, &offender, sizeof(offender)));
        assert(size == sizeof(destination) && destination.sin6_family == AF_INET6 &&
            !destination.sin6_port && !memcmp(&destination.sin6_addr, &loop6, 16));
        assert(task_packet_recv_ex(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE,
            NULL, NULL, &info) == -LINUX_EAGAIN);
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, &offender);
        size = sizeof(destination);
        assert(task_packet_recv(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE | MSG_PEEK,
            (uintptr_t)&destination, (uintptr_t)&size) == 12);
        assert(size == sizeof(destination) && destination.sin6_family == AF_INET6 &&
            !memcmp(&destination.sin6_addr, &loop6, 16));
        assert(task_packet_recv(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE, 0, 0)
            == -LINUX_EAGAIN);
        assert(task_packet_recv(&files[fd], bytes, sizeof(bytes), 0, 0, 0) == 8);
        assert(!memcmp(bytes, reply, sizeof(reply)));
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, NULL);
        allocation_fail_after = 0;
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, NULL);
        allocation_fail_after = -1;
        assert(task_packet_recv_ex(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE,
            NULL, NULL, &info) == 12);
        assert(task_packet_recv_ex(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE,
            NULL, NULL, &info) == -LINUX_EAGAIN);
        allocation_fail_after = 0;
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, NULL);
        allocation_fail_after = -1;
        assert(task_packet_recv(&files[fd], bytes, sizeof(bytes), 0, 0, 0) == -LINUX_EHOSTUNREACH);
        for (unsigned i = 0; i < 40; ++i)
            net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, NULL);
        unsigned queued = 0;
        while (task_packet_recv_ex(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE,
            NULL, NULL, &info) == 12) ++queued;
        assert(queued == 32 && !(task_packet_poll(&files[fd], POLLIN) & POLLERR));
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, NULL);
        enabled = 0;
        assert(!syscall_packet(__NR_setsockopt, fd, SOL_IPV6, IPV6_RECVERR,
            (uintptr_t)&enabled, sizeof(enabled), 0));
        assert(task_packet_recv_ex(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE,
            NULL, NULL, &info) == -LINUX_EAGAIN);
        assert(task_packet_recv(&files[fd], bytes, sizeof(bytes), 0, 0, 0) == -LINUX_EHOSTUNREACH);
        enabled = 1;
        assert(!syscall_packet(__NR_setsockopt, fd, SOL_IPV6, IPV6_RECVERR,
            (uintptr_t)&enabled, sizeof(enabled), 0));
        net_ipv6_socket_extended_error_on(NULL, 1, quote, sizeof(quote), &error, NULL);
        close_packet(fd);
        assert(allocations == baseline);
    }
    current.cap_effective = capabilities;
    puts("PASS raw/ping IPv6 error queue, ID/network isolation, metadata, bounds, OOM and cleanup");
}

/** @brief Exercise raw/ping socket isolation with an explicit per-network ping policy. */
static void test_raw6_creating_network(void)
{
    struct task saved = current;
    unsigned baseline = allocations;
    struct net_namespace *spaces[2];
    int raw[3], ping[3];
    struct sockaddr_in6 address = {.sin6_family = AF_INET6, .sin6_addr = loop6};
    current.cap_effective |= 1ULL << CAP_NET_RAW;
    for (unsigned i = 0; i < 3; ++i) {
        if (i < 2) {
            assert(!net_namespace_create(NULL, &spaces[i]));
            enable_loopback(spaces[i]);
            const uint32_t groups[2] = {current.egid, current.egid};
            net_ping_group_set(spaces[i], groups);
        }
        current.net_ns = i < 2 ? spaces[i] : NULL;
        raw[i] = (int)syscall_packet(__NR_socket, AF_INET6, SOCK_RAW | SOCK_NONBLOCK,
                                     IPPROTO_ICMPV6, 0, 0, 0);
        ping[i] = (int)syscall_packet(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK,
                                      IPPROTO_ICMPV6, 0, 0, 0);
        assert(raw[i] >= 0 && ping[i] >= 0);
        assert(task_packet_namespace(&files[raw[i]]) == current.net_ns);
        assert(task_packet_namespace(&files[ping[i]]) == current.net_ns);
        address.sin6_port = 0;
        assert(!syscall_packet(__NR_bind, raw[i], (uintptr_t)&address, sizeof(address), 0, 0, 0));
        address.sin6_port = swap16(55300);
        assert(!syscall_packet(__NR_bind, ping[i], (uintptr_t)&address, sizeof(address), 0, 0, 0));
        assert(!syscall_packet(__NR_connect, raw[i], (uintptr_t)&address, sizeof(address), 0, 0, 0));
        assert(!syscall_packet(__NR_connect, ping[i], (uintptr_t)&address, sizeof(address), 0, 0, 0));
    }
    current.net_ns = spaces[0];
    int conflict = (int)syscall_packet(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK,
                                       IPPROTO_ICMPV6, 0, 0, 0);
    assert(conflict >= 0);
    assert(syscall_packet(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0, 0) == -LINUX_EADDRINUSE);
    close_packet(conflict);
    for (unsigned i = 0; i < 2; ++i) {
        current.net_ns = spaces[1 - i];
        const char physical[] = "eth0", loopback[] = "lo";
        assert(syscall_packet(__NR_setsockopt, raw[i], SOL_SOCKET, SO_BINDTODEVICE,
                              (uintptr_t)physical, sizeof(physical), 0) == -LINUX_ENODEV);
        assert(!syscall_packet(__NR_setsockopt, raw[i], SOL_SOCKET, SO_BINDTODEVICE,
                               (uintptr_t)loopback, sizeof(loopback), 0));
        int selected = NET_IF_LOOPBACK;
        assert(!syscall_packet(__NR_setsockopt, raw[i], SOL_SOCKET, SO_BINDTOIFINDEX,
                               (uintptr_t)&selected, sizeof(selected), 0));
        selected = -1;
        uint32_t option_length = sizeof(selected);
        assert(!syscall_packet(__NR_getsockopt, raw[i], SOL_SOCKET, SO_BINDTOIFINDEX,
                               (uintptr_t)&selected, (uintptr_t)&option_length, 0));
        assert(selected == NET_IF_LOOPBACK && option_length == sizeof(selected));
        uint8_t echo[8] = {128};
        assert(task_packet_send(&files[raw[i]], echo, sizeof(echo), 0, 0, 0) == 8);
        assert(task_packet_available(&files[raw[i]]) == 8);
        assert(!task_packet_available(&files[raw[1 - i]]) && !task_packet_available(&files[raw[2]]));
        char data[16];
        assert(task_packet_recv(&files[raw[i]], data, sizeof(data), 0, 0, 0) == 8);
        assert(task_packet_send(&files[ping[i]], echo, sizeof(echo), 0, 0, 0) == 8);
        assert(task_packet_recv(&files[raw[i]], data, sizeof(data), 0, 0, 0) == 8);
        assert((unsigned char)data[4] == (55300 >> 8) && (unsigned char)data[5] == (55300 & 255));
        uint8_t reply[8] = {129, 0, 0, 0, 55300 >> 8, 55300 & 255};
        net_raw6_input(spaces[i], &loop6, &loop6, IPPROTO_ICMPV6, reply, sizeof(reply), 1, 64);
        assert(task_packet_available(&files[ping[i]]) == 8);
        assert(!task_packet_available(&files[ping[1 - i]]) && !task_packet_available(&files[ping[2]]));
        assert(task_packet_recv(&files[ping[i]], data, sizeof(data), 0, 0, 0) == 8);
        assert(task_packet_recv(&files[raw[i]], data, sizeof(data), 0, 0, 0) == 8);
        current.net_ns = spaces[i];
        check_proc_socket("raw6", raw[i], raw[1 - i]);
        check_proc_socket("raw6", ping[i], ping[1 - i]);
        spaces[i]->loopback.up = false;
        assert(task_packet_send(&files[raw[i]], echo, sizeof(echo), 0, 0, 0) == -LINUX_ENETDOWN);
        assert(!task_packet_available(&files[raw[i]]));
        spaces[i]->loopback.up = true;
    }
    uint8_t quote[48] = {0x60};
    net_put_u16(quote + 4, 8);
    quote[6] = IPPROTO_ICMPV6;
    memcpy(quote + 8, &loop6, 16);
    memcpy(quote + 24, &loop6, 16);
    quote[40] = 128;
    quote[44] = 55300 >> 8;
    quote[45] = 55300 & 255;
    current.net_ns = spaces[1];
    net_ipv6_socket_error_on(spaces[0], 1, quote, sizeof(quote), LINUX_EHOSTUNREACH, 0);
    char data[16];
    assert(task_packet_recv(&files[raw[0]], data, sizeof(data), 0, 0, 0) == -LINUX_EHOSTUNREACH);
    assert(task_packet_recv(&files[ping[0]], data, sizeof(data), 0, 0, 0) == -LINUX_EHOSTUNREACH);
    assert(task_packet_recv(&files[raw[1]], data, sizeof(data), 0, 0, 0) == -LINUX_EAGAIN);
    assert(task_packet_recv(&files[ping[1]], data, sizeof(data), 0, 0, 0) == -LINUX_EAGAIN);
    net_packet_device_detached(1);
    assert(task_packet_recv(&files[raw[0]], data, sizeof(data), 0, 0, 0) == -LINUX_EAGAIN);
    current.net_ns = NULL;
    char output[4096] = {0}, identity[64];
    struct text_stream stream = {.buffer = output, .capacity = sizeof(output) - 1};
    net_ipv6_transport_proc_emit(&stream, "raw6");
    snprintf(identity, sizeof(identity), " 0 %llu\n", (unsigned long long)files[raw[2]].socket_ino);
    assert(strstr(output, identity));
    snprintf(identity, sizeof(identity), " 0 %llu\n", (unsigned long long)files[raw[0]].socket_ino);
    assert(!strstr(output, identity));
    for (unsigned i = 0; i < 3; ++i) {
        struct net_namespace *ns = i < 2 ? spaces[i] : NULL;
        uint8_t reply[8] = {129, 0, 0, 0, 55300 >> 8, 55300 & 255};
        net_raw6_input(ns, &loop6, &loop6, IPPROTO_ICMPV6, reply, sizeof(reply), 1, 64);
        if (ns) {
            assert(ns->references == 3);
            net_namespace_put(ns);
        }
        close_packet(raw[i]);
        close_packet(ping[i]);
    }
    current = saved;
    assert(allocations == baseline);
    puts("PASS raw IPv6/ping creating-net same ID, OFD output, input, proc, errors and retained release");
}

/** @brief Run IPv6 transport cases with ping sockets enabled for the fixture group.
 * @return Zero after all transport and resource-lifetime assertions pass.
 */
int main(void)
{
    current.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    const uint32_t groups[2] = {current.egid, current.egid};
    net_ping_group_set(NULL, groups);
    test_packet6_error_queue();
    test_raw6_creating_network();
    test_udp6_namespace_bind(false);
    test_udp6_namespace_bind(true);
    test_udp_namespace_failures_and_owner(AF_INET6);
    test_bind_scope();
    int fd = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    assert(fd >= 0);
    int domain = -1;
    uint32_t length = sizeof(domain);
    assert(call(__NR_getsockopt, fd, SOL_SOCKET, SO_DOMAIN,
                (uintptr_t)&domain, (uintptr_t)&length) == 0);
    assert(domain == AF_INET6);
    int receiver = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    assert(receiver >= 0);
    struct sockaddr_in6 local = {.sin6_family = AF_INET6, .sin6_port = swap16(55001), .sin6_addr = loop6};
    assert(call(__NR_bind, receiver, (uintptr_t)&local, sizeof(local), 0, 0) == 0);
    uint32_t output_index = swap32(2);
    assert(!call(__NR_setsockopt, fd, SOL_IPV6, IPV6_UNICAST_IF,
                 (uintptr_t)&output_index, sizeof(output_index)));
    assert(task_udp_send(&files[fd], "wrong-link", 10, 0,
                         (uintptr_t)&local, sizeof(local)) == -LINUX_ENETUNREACH);
    assert(!call(__NR_setsockopt, receiver, SOL_IPV6, IPV6_UNICAST_IF,
                 (uintptr_t)&output_index, sizeof(output_index)));
    output_index = swap32(NET_IF_LOOPBACK);
    assert(!call(__NR_setsockopt, fd, SOL_IPV6, IPV6_UNICAST_IF,
                 (uintptr_t)&output_index, sizeof(output_index)));
    assert(call(__NR_connect, fd, (uintptr_t)&local, sizeof(local), 0, 0) == 0);
    assert(task_udp_send(&files[fd], "hello6", 6, 0, 0, 0) == 6);
    struct udp_socket conflict = {.ipv6=true,.ifindex=2,.connected=true,
        .remote6=loop6,.remote_scope6=1,.remote_port=55001};
    assert(udp6_send(&conflict, "scope", 5, 0, 0, NULL) == -LINUX_EINVAL);
    char payload[16] = {0};
    struct sockaddr_in6 source = {0};
    uint32_t source_length = sizeof(source);
    assert(task_udp_recv(&files[receiver], payload, sizeof(payload), 0, 1,
                         (uintptr_t)&source_length) == -LINUX_EFAULT);
    assert(task_udp_available(&files[receiver]) == 6);
    assert(task_udp_recv(&files[receiver], payload, sizeof(payload), MSG_PEEK, 0, 0) == 6);
    assert(task_udp_available(&files[receiver]) == 6);
    assert(task_udp_recv(&files[receiver], payload, sizeof(payload), 0,
                         (uintptr_t)&source, (uintptr_t)&source_length) == 6);
    assert(source_length == 28 && source.sin6_family == AF_INET6 && !memcmp(&source.sin6_addr, &loop6, 16));
    assert(!memcmp(payload, "hello6", 6));
    char large[4096], received[4096];
    for (unsigned i = 0; i < sizeof(large); ++i) large[i] = (char)(i * 17u);
    assert(task_udp_send(&files[fd], large, sizeof(large), 0, 0, 0) == sizeof(large));
    assert(task_udp_recv(&files[receiver], received, sizeof(received), 0, 0, 0) == sizeof(received));
    assert(!memcmp(large, received, sizeof(large)));
    assert(call(__NR_bind, fd, 1, sizeof(local), 0, 0) == -LINUX_EFAULT);
    int option = 1;
    assert(call(__NR_setsockopt, fd, SOL_IPV6, IPV6_V6ONLY, (uintptr_t)&option, 4) == -LINUX_EINVAL);
    assert(call(__NR_setsockopt, receiver, SOL_IPV6, 12345, (uintptr_t)&option, 4) == -LINUX_ENOPROTOOPT);
    task_udp_release(&files[receiver]);
    files[receiver].used = 0;
    task_udp_release(&files[fd]);
    files[fd].used = 0;
    int v6 = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    int v4 = open_socket();
    struct sockaddr_in6 any6 = {.sin6_family = AF_INET6, .sin6_port = swap16(55002),
        .sin6_scope_id = 0xa5a5a5a5u};
    struct sockaddr_in any4 = {.sin_family = AF_INET, .sin_port = swap16(55002)};
    assert(call(__NR_bind, v6, (uintptr_t)&any6, sizeof(any6), 0, 0) == 0);
    assert(call(__NR_bind, v4, (uintptr_t)&any4, sizeof(any4), 0, 0) == -LINUX_EADDRINUSE);
    task_udp_release(&files[v6]); files[v6].used = 0;
    v6 = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    assert(call(__NR_setsockopt, v6, SOL_IPV6, IPV6_V6ONLY, (uintptr_t)&option, 4) == 0);
    assert(call(__NR_bind, v6, (uintptr_t)&any6, sizeof(any6), 0, 0) == 0);
    assert(call(__NR_bind, v4, (uintptr_t)&any4, sizeof(any4), 0, 0) == 0);
    task_udp_release(&files[v6]); files[v6].used = 0;
    task_udp_release(&files[v4]); files[v4].used = 0;
    current.cap_effective |= 1ULL << CAP_NET_RAW;
    int raw = (int)syscall_packet(__NR_socket, AF_INET6, SOCK_RAW | SOCK_NONBLOCK, IPPROTO_ICMPV6, 0, 0, 0);
    assert(raw >= 0);
    assert(syscall_packet(__NR_connect, raw, (uintptr_t)&local, sizeof(local), 0, 0, 0) == 0);
    assert(syscall_packet(__NR_setsockopt, raw, SOL_IPV6, IPV6_RECVPKTINFO, (uintptr_t)&option, 4, 0) == 0);
    assert(syscall_packet(__NR_setsockopt, raw, SOL_IPV6, IPV6_RECVHOPLIMIT, (uintptr_t)&option, 4, 0) == 0);
    assert(syscall_packet(__NR_setsockopt, raw, SOL_IPV6, IPV6_2292HOPLIMIT, (uintptr_t)&option, 4, 0) == 0);
    uint8_t echo[8] = {128,0,0,0,1,2,3,4};
    assert(task_packet_send(&files[raw], echo, sizeof(echo), 0, 0, 0) == sizeof(echo));
    struct net_udp_rx_info info;
    source_length = 0;
    assert(task_packet_recv_ex(&files[raw], payload, sizeof(payload), 0, &source, &source_length, &info) == sizeof(echo));
    assert(source_length == 28 && info.pktinfo && info.hoplimit && info.old_hoplimit && info.ifindex == 1 && info.hops == 64);
    assert(!memcmp(&info.destination, &loop6, 16) && payload[0] == (char)128);
    assert(syscall_packet(__NR_setsockopt, raw, SOL_IPV6, IPV6_CHECKSUM, (uintptr_t)&option, 4, 0) == -LINUX_EINVAL);
    int checksum_offset = 2;
    assert(syscall_packet(__NR_setsockopt, raw, PACKET_SOL_RAW, IPV6_CHECKSUM, (uintptr_t)&checksum_offset, 4, 0) == 0);
    uint32_t filter[8] = {0}; filter[4] = 1;
    assert(syscall_packet(__NR_setsockopt, raw, IPPROTO_ICMPV6, PACKET_ICMP6_FILTER,
                          (uintptr_t)filter, sizeof(filter), 0) == 0);
    assert(task_packet_send(&files[raw], echo, sizeof(echo), 0, 0, 0) == sizeof(echo));
    assert(task_packet_recv(&files[raw], payload, sizeof(payload), 0, 0, 0) == -LINUX_EAGAIN);
    uint32_t filter_read[8] = {0}; uint32_t filter_length = sizeof(filter_read);
    assert(syscall_packet(__NR_getsockopt, raw, IPPROTO_ICMPV6, PACKET_ICMP6_FILTER,
                          (uintptr_t)filter_read, (uintptr_t)&filter_length, 0) == 0);
    assert(filter_length == sizeof(filter) && !memcmp(filter, filter_read, sizeof(filter)));
    int64_t timeout[2] = {-1, 500000};
    assert(syscall_packet(__NR_setsockopt, raw, SOL_SOCKET, SO_RCVTIMEO,
                          (uintptr_t)timeout, sizeof(timeout), 0) == 0);
    files[raw].flags &= ~RELIEFOS_O_NONBLOCK;
    current.socket_io_deadline = 0;
    assert(task_packet_recv(&files[raw], payload, sizeof(payload), 0, 0, 0) == -LINUX_EAGAIN);
    uint32_t timeout_length = sizeof(timeout);
    assert(syscall_packet(__NR_getsockopt, raw, SOL_SOCKET, SO_RCVTIMEO,
                          (uintptr_t)timeout, (uintptr_t)&timeout_length, 0) == 0);
    assert(timeout[0] == 0 && timeout[1] == 0);
    current.socket_io_deadline = 0; current.socket_io_timed = false;
    task_packet_release(&files[raw]); files[raw].used = 0;
    current.cap_effective &= ~(1ULL << CAP_NET_RAW);
    assert(syscall_packet(__NR_socket, AF_INET6, SOCK_RAW, IPPROTO_ICMPV6, 0, 0, 0) == -LINUX_EPERM);
    v6 = (int)call(__NR_socket, AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    v4 = open_socket();
    struct sockaddr_in local4 = {.sin_family = AF_INET, .sin_port = swap16(55003),
                                  .sin_addr.s_addr = swap32(0x7f000001)};
    assert(call(__NR_bind, v4, (uintptr_t)&local4, sizeof(local4), 0, 0) == 0);
    struct sockaddr_in6 mapped = {.sin6_family = AF_INET6, .sin6_port = local4.sin_port,
                                   .sin6_addr = udp6_map(0x7f000001)};
    assert(call(__NR_connect, v6, (uintptr_t)&mapped, sizeof(mapped), 0, 0) == 0);
    assert(task_udp_send(&files[v6], "map", 3, 0, 0, 0) == 3);
    struct sockaddr_in from4; uint32_t from4_length = sizeof(from4);
    assert(task_udp_recv(&files[v4], payload, sizeof(payload), 0,
                         (uintptr_t)&from4, (uintptr_t)&from4_length) == 3);
    assert(task_udp_send(&files[v4], "reply", 5, 0, (uintptr_t)&from4, sizeof(from4)) == 5);
    source_length = sizeof(source);
    assert(task_udp_recv(&files[v6], payload, sizeof(payload), 0,
                         (uintptr_t)&source, (uintptr_t)&source_length) == 5);
    assert(udp6_mapped(&source.sin6_addr) && udp6_unmap(&source.sin6_addr) == 0x7f000001);
    task_udp_release(&files[v6]); files[v6].used = 0;
    task_udp_release(&files[v4]); files[v4].used = 0;
    loopback_bytes = loopback_packets = 0;
    return ipv4_udp_regression_main();
}

const uint8_t *netdev_mac(uint32_t index) { (void)index; return e1000_mac(); }
int netdev_send(uint32_t index, const void *frame, uint32_t length)
{ (void)index; return e1000_send(frame, length); }
int net_ipv4_send_raw_on(struct net_namespace *ns, uint32_t index, uint32_t destination, uint32_t source,
    uint8_t protocol, bool hdrincl, const void *data, uint32_t length)
{ (void)index; if (ns) return -LINUX_ENETUNREACH; return net_ipv4_send_raw(destination,source,protocol,hdrincl,data,length); }

struct net_interface *net_interface_get(struct net_namespace *ns, uint32_t index)
{
    static struct net_interface ethernet = {.index = 2, .up = true};
    return !ns && index >= 2 ? &ethernet : NULL;
}
uint32_t net_interface_mtu(const struct net_interface *iface)
{ assert(iface); return 1500; }

bool net_interface_is_up(struct net_namespace *ns, uint32_t index)
{ return net_interface_is_ready(ns, index); }

const uint8_t *net_interface_mac(struct net_namespace *ns, uint32_t index)
{ assert(!ns); return netdev_mac(index); }
int net_interface_transmit(struct net_namespace *ns, uint32_t index, const void *data, uint32_t length)
{ assert(!ns); return netdev_send(index, data, length); }
