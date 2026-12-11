#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <reliefnt/net_namespace.h>
#include <linux/in.h>
#include "../../net/socket/udp.c"
#include "../../net/interface/socket.c"
#include "../../net/utility.c"
/** @brief Capture a real UDP wire frame on a modeled hardware link.
 * @param index Output interface. @param frame Borrowed frame. @param length Bytes.
 * @return Zero during capture or ENETDOWN for the default disconnected fixture. */
static int fixture_udp_wire_send(struct net_namespace *ns, uint32_t index, const void *frame, uint32_t length);
/** @brief Supply a deterministic Ethernet header for the wire builder.
 * @param index Output interface. @param frame Writable Ethernet header.
 * @param mac Destination MAC. @param type Host-order EtherType. */
static void fixture_udp_write_eth(struct net_namespace *ns, uint32_t index, uint8_t *frame, const uint8_t *mac, uint16_t type);
/** @brief Borrow the modeled hardware interface for IPv4 broadcast selection.
 * @param ns Creating network. @param index Requested link. @return Interface or NULL. */
static struct net_interface *fixture_udp_interface_get(struct net_namespace *ns, uint32_t index);
/** @brief Resolve a peer on one of the two modeled Ethernet links.
 * @param index Output link. @param ip Peer address. @param timeout_ms Bounded wait.
 * @param mac Writable six-byte result. @return Zero or ENETUNREACH. */
static int fixture_udp_resolve_mac(struct net_namespace *ns, uint32_t index, uint32_t ip, uint32_t timeout_ms, uint8_t mac[6]);
static uint16_t fixture_udp_ipv4_id;
static const uint8_t fixture_udp_broadcast_mac[6] = {255,255,255,255,255,255};
/* Keep hardware receive parsing real alongside controlled transmit routing. */
#define net_ipv4_send_udp_on fixture_hardware_send_udp_on
#define net_ipv4_send_udp fixture_hardware_send_udp
#define net_ipv4_send_udp_options fixture_hardware_send_udp_options
#define net_interface_transmit fixture_udp_wire_send
#define net_write_eth_on fixture_udp_write_eth
#define net_interface_get fixture_udp_interface_get
#define net_resolve_mac_on fixture_udp_resolve_mac
#define net_ipv4_id fixture_udp_ipv4_id
#define net_broadcast_mac fixture_udp_broadcast_mac
#include "../../net/ipv4/udp.c"
#undef net_ipv4_send_udp
#undef net_ipv4_send_udp_on
#undef net_ipv4_send_udp_options
#undef net_interface_transmit
#undef net_write_eth_on
#undef net_interface_get
#undef net_resolve_mac_on
#undef net_ipv4_id
#undef net_broadcast_mac

#ifndef IPV6_TRANSPORT_FIXTURE
#define net_interface_transmit fixture_udp_wire_send
#define net_resolve_mac_on fixture_udp_resolve_mac
#define net_broadcast_mac fixture_udp_broadcast_mac
#include "../../net/ipv4/core.c"
#undef net_interface_transmit
#undef net_resolve_mac_on
#undef net_broadcast_mac

const uint8_t *net_interface_mac(struct net_namespace *ns, uint32_t index)
{
    static const uint8_t mac[2][6] = {{2, 0, 0, 0, 0, 2}, {2, 0, 0, 0, 0, 3}};
    assert(fixture_udp_interface_get(ns, index));
    return mac[index - 2];
}

void net_packet_input_on(struct net_namespace *ns, uint32_t index, const void *frame, uint32_t length)
{
    (void)ns;
    (void)index;
    (void)frame;
    (void)length;
    assert(!"UDP fixture does not send raw loopback packets");
}
/* TCP ingress has its own real transport fixture. */
void net_handle_tcp_on(struct net_namespace *ns, uint32_t index, const uint8_t *ip,
                        uint32_t length, uint32_t header, uint32_t source,
                        const uint8_t *mac, struct net_tcp_wait *wait)
{ (void)ns; (void)index; (void)ip; (void)length; (void)header; (void)source; (void)mac; (void)wait; abort(); }
#endif

static struct task current;
static struct task_file files[80];
static unsigned udp_epoll_error_notifications;
static uintptr_t udp_epoll_last_error_source;
static bool udp_epoll_error_ready_at_notification;
static unsigned allocations;
static int allocation_fail_after = -1;
static bool fail_fd;
static unsigned sleeps;
static uint64_t ticks = 100;
static bool capture_udp_wire;
static uint8_t udp_wire_frame[NET_FRAME_MAX];
static uint32_t udp_wire_length, udp_wire_ifindex;
struct task *sched_current_task(void) { return &current; }
void task_epoll_notify_source(enum kernel_poll_source_type type, uintptr_t id,
                             uint32_t events)
{
    if (type != KERNEL_POLL_SOURCE_UDP || !(events & POLLERR)) return;
    ++udp_epoll_error_notifications;
    udp_epoll_last_error_source = id;
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); ++i)
        if (files[i].used && files[i].kind == TASK_FILE_KIND_UDP &&
            (uintptr_t)files[i].aux == id)
            udp_epoll_error_ready_at_notification =
                (task_udp_poll(&files[i], 0) & POLLERR) != 0;
}
void *kernel_malloc(size_t bytes)
{
    if (allocation_fail_after == 0) return NULL;
    if (allocation_fail_after > 0) --allocation_fail_after;
    void *memory = calloc(1, bytes);
    if (memory) ++allocations;
    return memory;
}
void kernel_free(void *p) { if (p) { assert(allocations); --allocations; free(p); } }
uint64_t time_ticks(void) { return ticks; }
/** @brief Model wall and boot clocks deterministically from fixture ticks.
 * @param clock Linux non-CPU clock selector. @param value Writable timespec.
 * @return Zero or EINVAL for an unsupported selector, preserving failed output.
 * Wall clocks use Unix epoch 1700000000 and all results have normalized nanoseconds. */
int time_clock_get(int clock, struct linux_timespec *value)
{
    int64_t epoch = 0;
    switch (clock) {
    case LINUX_CLOCK_REALTIME:
    case LINUX_CLOCK_REALTIME_COARSE: epoch = 1700000000; break;
    case LINUX_CLOCK_MONOTONIC:
    case LINUX_CLOCK_MONOTONIC_RAW:
    case LINUX_CLOCK_MONOTONIC_COARSE:
    case LINUX_CLOCK_BOOTTIME: break;
    default: return -LINUX_EINVAL;
    }
    assert(value);
    *value = (struct linux_timespec){
        .tv_sec = epoch + (int64_t)(ticks / RELIEFNT_TICK_HZ),
        .tv_nsec = (int64_t)(ticks % RELIEFNT_TICK_HZ * (1000000000ULL / RELIEFNT_TICK_HZ))};
    return 0;
}
void sched_sleep_current_until(uint64_t tick) { assert(tick == ticks + 1); ++sleeps; }
bool user_range_ok(uint64_t address, uint64_t size) { (void)size; return address > 4096; }
bool user_range_writable(uint64_t address, uint64_t size) { return user_range_ok(address, size); }
int user_range_readable(uint64_t address, uint64_t size)
{ return user_range_ok(address, size) ? 0 : -LINUX_EFAULT; }
int task_allocate_fd(struct task *task, int minimum, struct task_file **out)
{
    (void)task;
    if (fail_fd) return -LINUX_EMFILE;
    for (unsigned i = minimum; i < 80; ++i) if (!files[i].used) {
        files[i].used = 1; *out = &files[i]; return (int)i;
    }
    return -LINUX_EMFILE;
}
struct task_file *task_file_for_fd(struct task *task, int fd)
{ (void)task; return fd >= 0 && fd < 80 && files[fd].used ? &files[fd] : NULL; }
int net_get_config(struct reliefos_net_config *config)
{ *config = (struct reliefos_net_config){.local_ip = 0x0a00020f}; return 0; }
void net_poll_packets(void) {}
void net_poll_datagram_reply(uint32_t ifindex) { (void)ifindex; }
#ifndef IPV6_TRANSPORT_FIXTURE
__attribute__((weak)) void net_tcp6_proc_emit(struct net_namespace *ns, struct text_stream *stream)
{ (void)ns; (void)stream; abort(); }
/* This legacy fixture exercises IPv4 only; IPv6 dependencies are supplied by
 * the dedicated IPv6 transport fixture with an actual deferred link model. */
__attribute__((weak)) void kernel_poll_readiness_notify(void) {}
__attribute__((weak)) uint32_t net_ipv6_addresses(struct net_namespace *ns, struct net_ipv6_address *out,uint32_t capacity)
{ (void)ns; (void)out; (void)capacity; return 0; }
__attribute__((weak)) int net_ipv6_route(struct net_namespace *ns, const struct in6_addr *destination,uint32_t scope,
                                         const struct in6_addr *bound,struct net_ipv6_path *path)
{ (void)ns; (void)destination; (void)scope; (void)bound; (void)path; return -LINUX_ENETUNREACH; }
__attribute__((weak)) uint16_t net_ipv6_checksum(const struct in6_addr *source,const struct in6_addr *destination,
                                                  uint8_t protocol,const void *data,uint32_t length)
{ (void)source; (void)destination; (void)protocol; (void)data; (void)length; return 0; }
__attribute__((weak)) int net_ipv6_output(struct net_namespace *ns, const struct net_ipv6_path *path,uint8_t protocol,const void *data,
                                           uint32_t length,int hops,uint32_t flowinfo,bool df,bool multicast_loop)
{ (void)ns; (void)path; (void)protocol; (void)data; (void)length; (void)hops; (void)flowinfo; (void)df; (void)multicast_loop; return -LINUX_ENETUNREACH; }
__attribute__((weak)) int net_ipv6_multicast_change(struct net_namespace *ns, const struct in6_addr *address,uint32_t ifindex,int delta)
{ (void)ns; (void)address; (void)ifindex; (void)delta; return -LINUX_ENETUNREACH; }
#endif
int net_ipv4_send_udp(uint32_t source, uint32_t destination, uint16_t source_port,
                       uint16_t destination_port, const void *data, uint32_t length)
{ (void)source; (void)destination; (void)source_port; (void)destination_port; (void)data; (void)length; return -LINUX_ENETDOWN; }

/* Namespace-owned loopback state follows the real interface provider contract. */
static void enable_loopback(struct net_namespace *ns)
{
    ns->loopback.up = true;
    ns->loopback.config.local_ip = 0x7f000001;
    ns->loopback.config.subnet_mask = 0xff000000;
}
uint32_t net_interface_for_ipv4(struct net_namespace *ns, uint32_t ip)
{
    if ((ip >> 24) == 127)
        return !ns || ns->loopback.config.local_ip ? NET_IF_LOOPBACK : 0;
    if (ns) return 0;
    return ip == 0x0a00020f ? 2 : ip == 0x0a00030f ? 3 : 0;
}
bool net_interface_exists(struct net_namespace *ns, uint32_t index)
{ return index == NET_IF_LOOPBACK || (!ns && index >= 2 && index <= 3); }
bool net_interface_is_ready(struct net_namespace *ns, uint32_t index)
{ return net_interface_exists(ns, index) && (!ns || ns->loopback.up); }
int net_interface_get_config(struct net_namespace *ns, uint32_t index, struct reliefos_net_config *config)
{
    if (!net_interface_exists(ns, index)) return -LINUX_ENODEV;
    *config = (struct reliefos_net_config){.local_ip = index == NET_IF_LOOPBACK ?
        0x7f000001 : index == 3 ? 0x0a00030f : 0x0a00020f};
    return 0;
}
uint32_t net_interface_index(struct net_namespace *ns, const char *name)
{
    if (!strcmp(name, "lo")) return NET_IF_LOOPBACK;
    if (ns) return 0;
    return !strcmp(name, "eth0") ? 2 : !strcmp(name, "eth1") ? 3 : 0;
}
bool net_interface_name(struct net_namespace *ns, uint32_t index, char out[16])
{
    if (!net_interface_exists(ns, index)) return false;
    strcpy(out, index == 1 ? "lo" : index == 2 ? "eth0" : "eth1");
    return true;
}
uint32_t netdev_next(uint32_t after) { return after < 2 ? 2 : after == 2 ? 3 : 0; }
uint32_t net_interface_next(struct net_namespace *ns, uint32_t after)
{ return after < NET_IF_LOOPBACK ? NET_IF_LOOPBACK : ns ? 0 : netdev_next(after); }
int net_ipv4_route_lookup(struct net_namespace *ns, uint32_t destination, uint32_t source,
                          uint32_t scope, struct net_ipv4_path *path)
{
    if (scope && !net_interface_exists(ns, scope)) return -LINUX_ENODEV;
    if (source && !net_interface_for_ipv4(ns, source)) return -LINUX_EADDRNOTAVAIL;
    uint32_t index = net_interface_for_ipv4(ns, destination);
    if (index) {
        if (scope && scope != index) return -LINUX_ENETUNREACH;
        if (!net_interface_is_ready(ns, index)) return -LINUX_ENETDOWN;
    } else {
        if (ns) return -LINUX_ENETUNREACH;
        index = scope ? scope : 2;
        if (index == NET_IF_LOOPBACK) return -LINUX_ENETUNREACH;
    }
    uint32_t local = index == NET_IF_LOOPBACK ? 0x7f000001 :
        index == 3 ? 0x0a00030f : 0x0a00020f;
    *path = (struct net_ipv4_path){.ifindex = index, .source = source ? source : local,
        .destination = destination, .next_hop = destination};
    return 0;
}
int net_ipv4_send_udp_on(struct net_namespace *ns, uint32_t index, uint32_t source,
                          uint32_t destination, uint16_t source_port, uint16_t destination_port,
                          const void *data, uint32_t length)
{
    struct net_ipv4_path path;
    int result = net_ipv4_route_lookup(ns, destination, source, index, &path);
    if (result) return result;
    return net_ipv4_send_udp(path.source, destination, source_port, destination_port, data, length);
}

int net_ipv4_send_udp_options(struct net_namespace *ns, uint32_t index, uint32_t source,
                               uint32_t destination, uint16_t source_port, uint16_t destination_port,
                               const void *data, uint32_t length, uint8_t ttl, bool dont_fragment)
{
    (void)ttl;
    (void)dont_fragment;
    return net_ipv4_send_udp_on(ns, index, source, destination, source_port, destination_port, data, length);
}

/** @copydoc fixture_udp_wire_send */
static int fixture_udp_wire_send(struct net_namespace *ns, uint32_t index, const void *frame, uint32_t length)
{
    assert(!ns);
    if (!capture_udp_wire) return -LINUX_ENETDOWN;
    assert(index >= 2 && index <= 3 && length <= sizeof(udp_wire_frame));
    memcpy(udp_wire_frame, frame, length);
    udp_wire_length = length;
    udp_wire_ifindex = index;
    return 0;
}

/** @copydoc fixture_udp_write_eth */
static void fixture_udp_write_eth(struct net_namespace *ns, uint32_t index, uint8_t *frame, const uint8_t *mac, uint16_t type)
{
    assert(!ns);
    const uint8_t source[6] = {2, 0, 0, 0, 0, (uint8_t)index};
    memcpy(frame, mac, 6);
    memcpy(frame + 6, source, 6);
    net_put_u16(frame + 12, type);
}

/** @copydoc fixture_udp_interface_get */
static struct net_interface *fixture_udp_interface_get(struct net_namespace *ns, uint32_t index)
{
    static struct net_interface interfaces[2] = {
        {.index = 2, .broadcast = 0x0a0002ff, .up = true},
        {.index = 3, .broadcast = 0x0a0003ff, .up = true}};
    return !ns && index >= 2 && index <= 3 ? &interfaces[index - 2] : NULL;
}

/** @copydoc fixture_udp_resolve_mac */
static int fixture_udp_resolve_mac(struct net_namespace *ns, uint32_t index, uint32_t ip, uint32_t timeout_ms, uint8_t mac[6])
{
    (void)ip;
    (void)timeout_ms;
    assert(!ns);
    if (index < 2 || index > 3) return -LINUX_ENETUNREACH;
    const uint8_t peer[6] = {2, 0, 0, 0, 1, (uint8_t)index};
    memcpy(mac, peer, sizeof(peer));
    return 0;
}

static long call(uint64_t nr, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e)
{ return syscall_udp(nr, a, b, c, d, e, 0); }
static int open_socket(void)
{ return (int)call(__NR_socket, AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, 0, 0); }

static void test_udp_device_local_delivery(void)
{
    int sender = open_socket(), receiver = open_socket();
    assert(sender >= 0 && receiver >= 0);
    const char device[] = "eth1";
    assert(!call(__NR_setsockopt, receiver, SOL_SOCKET, SO_BINDTODEVICE, (uintptr_t)device, sizeof(device)));
    struct sockaddr_in local = {.sin_family=AF_INET,.sin_port=swap16(55009),
        .sin_addr.s_addr=swap32(0x0a00030f)};
    assert(!call(__NR_bind, receiver, (uintptr_t)&local, sizeof(local), 0, 0));
    assert(task_udp_send(&files[sender], "local", 5, 0, (uintptr_t)&local, sizeof(local)) == 5);
    char result[8];
    assert(task_udp_recv(&files[receiver], result, sizeof(result), 0, 0, 0) == 5);
    assert(!memcmp(result,"local",5));
    assert(!call(__NR_setsockopt, sender, SOL_SOCKET, SO_BINDTODEVICE, (uintptr_t)device, sizeof(device)));
    assert(task_udp_send(&files[sender], "bound", 5, 0, (uintptr_t)&local, sizeof(local)) == 5);
    assert(task_udp_recv(&files[receiver], result, sizeof(result), 0, 0, 0) == 5);
    assert(!memcmp(result,"bound",5));
    task_udp_release(&files[sender]); files[sender].used=0;
    task_udp_release(&files[receiver]); files[receiver].used=0;
    loopback_bytes = loopback_packets = 0;
}

static void close_udp(int fd)
{
    task_udp_release(&files[fd]);
    files[fd] = (struct task_file){0};
}

/** @brief Read a scalar option through the UDP syscall entry point.
 * @param fd Open datagram descriptor. @param level Linux option level.
 * @param option Linux option selector. @return Returned integer value. */
static int udp_option_get_int(int fd, int level, int option)
{
    int value = -99;
    uint32_t length = sizeof(value);
    assert(!call(__NR_getsockopt, fd, level, option,
                 (uintptr_t)&value, (uintptr_t)&length));
    assert(length == sizeof(value));
    return value;
}

/** @brief Check Linux priority values, both capabilities and failed-input rollback. */
static void test_udp_priority(void)
{
    struct task saved = current;
    const int privileged[] = {7, -1, INT32_MIN, INT32_MAX};
    const unsigned capabilities[] = {CAP_NET_RAW, CAP_NET_ADMIN};
    for (unsigned family = 0; family < 2; ++family) {
        current.cap_effective = 0;
        int fd = (int)call(__NR_socket, family ? AF_INET6 : AF_INET,
                           SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
        assert(fd >= 0);
        assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == 0);
        for (int value = 0; value <= 6; ++value) {
            assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                         (uintptr_t)&value, sizeof(value)));
            assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == value);
        }
        for (unsigned i = 0; i < sizeof(privileged) / sizeof(privileged[0]); ++i) {
            assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                        (uintptr_t)&privileged[i], sizeof(int)) == -LINUX_EPERM);
            assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == 6);
        }
        for (unsigned cap = 0; cap < sizeof(capabilities) / sizeof(capabilities[0]); ++cap) {
            current.cap_effective = 1ULL << capabilities[cap];
            for (unsigned i = 0; i < sizeof(privileged) / sizeof(privileged[0]); ++i) {
                assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                             (uintptr_t)&privileged[i], sizeof(int)));
                assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == privileged[i]);
            }
        }
        int value = 5;
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                     (uintptr_t)&value, sizeof(value)));
        for (uint32_t length = 0; length < sizeof(value); ++length)
            assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                        (uintptr_t)&value, length) == -LINUX_EINVAL);
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                    0, sizeof(value)) == -LINUX_EFAULT);
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                    (uintptr_t)&value, UINT32_MAX) == -LINUX_EINVAL);
        assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == 5);
        unsigned char output[8];
        for (uint32_t capacity = 1; capacity <= sizeof(output); ++capacity) {
            memset(output, 0xcc, sizeof(output));
            uint32_t length = capacity;
            assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                         (uintptr_t)output, (uintptr_t)&length));
            uint32_t copied = capacity < sizeof(value) ? capacity : sizeof(value);
            assert(length == copied && !memcmp(output, &value, copied));
            for (uint32_t i = copied; i < sizeof(output); ++i) assert(output[i] == 0xcc);
        }
        uint32_t length = 0;
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_PRIORITY, 0, (uintptr_t)&length));
        assert(!length);
        length = sizeof(value);
        assert(call(__NR_getsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                    0, (uintptr_t)&length) == -LINUX_EFAULT);
        assert(length == sizeof(value));
        assert(call(__NR_getsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                    (uintptr_t)&value, 0) == -LINUX_EFAULT);
        length = UINT32_MAX;
        assert(call(__NR_getsockopt, fd, SOL_SOCKET, SO_PRIORITY,
                    (uintptr_t)&value, (uintptr_t)&length) == -LINUX_EINVAL);
        close_udp(fd);
    }
    current = saved;
    puts("PASS UDP priority signed values, RAW/ADMIN capabilities, lengths and rollback");
}

/** @brief Keep priority authorization attached to the creating network owner. */
static void test_udp_priority_owner(void)
{
    struct task saved = current;
    unsigned baseline = allocations;
    struct user_namespace *owner, *sibling;
    struct net_namespace *ns;
    assert(!user_namespace_create(&current, &owner));
    assert(!user_namespace_create(&current, &sibling));
    assert(!net_namespace_create(owner, &ns));
    current.user_ns = owner;
    current.net_ns = ns;
    int owned = open_socket();
    current.net_ns = NULL;
    int initial = open_socket();
    assert(owned >= 0 && initial >= 0);
    const unsigned capabilities[] = {CAP_NET_RAW, CAP_NET_ADMIN};
    for (unsigned i = 0; i < sizeof(capabilities) / sizeof(capabilities[0]); ++i) {
        current.cap_effective = 1ULL << capabilities[i];
        current.user_ns = owner;
        current.net_ns = NULL;
        int value = -1;
        assert(!call(__NR_setsockopt, owned, SOL_SOCKET, SO_PRIORITY,
                     (uintptr_t)&value, sizeof(value)));
        current.net_ns = ns;
        assert(call(__NR_setsockopt, initial, SOL_SOCKET, SO_PRIORITY,
                    (uintptr_t)&value, sizeof(value)) == -LINUX_EPERM);
        current.user_ns = sibling;
        value = 7;
        assert(call(__NR_setsockopt, owned, SOL_SOCKET, SO_PRIORITY,
                    (uintptr_t)&value, sizeof(value)) == -LINUX_EPERM);
        assert(udp_option_get_int(owned, SOL_SOCKET, SO_PRIORITY) == -1);
        value = 6;
        assert(!call(__NR_setsockopt, owned, SOL_SOCKET, SO_PRIORITY,
                     (uintptr_t)&value, sizeof(value)));
    }
    current = saved;
    close_udp(owned);
    close_udp(initial);
    net_namespace_put(ns);
    user_namespace_put(owner);
    user_namespace_put(sibling);
    assert(allocations == baseline);
    puts("PASS UDP priority creating-network owner and sibling namespace authority");
}

/** @brief Retain all UDP TOS bits and update priority through Linux socket options. */
static void test_udp_tos(void)
{
    struct task saved = current;
    current.cap_effective = 0;
    int fd = open_socket();
    assert(fd >= 0);
    assert(udp_option_get_int(fd, SOL_IP, IP_TOS) == 0);
    const struct { int input, tos, priority; } cases[] = {
        {2, 2, 0}, {4, 4, 0}, {8, 8, 2}, {16, 16, 6}, {24, 24, 4},
        {47, 47, 2}, {184, 184, 4}, {-1, 255, 4}, {256, 0, 0}, {443, 187, 4}};
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        assert(!call(__NR_setsockopt, fd, SOL_IP, IP_TOS,
                     (uintptr_t)&cases[i].input, sizeof(int)));
        assert(udp_option_get_int(fd, SOL_IP, IP_TOS) == cases[i].tos);
        assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == cases[i].priority);
    }
    int value = 5;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_PRIORITY, (uintptr_t)&value, sizeof(value)));
    value = 187;
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_TOS, (uintptr_t)&value, sizeof(value)));
    assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == 5);
    value = 443;
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_TOS, (uintptr_t)&value, sizeof(value)));
    assert(udp_option_get_int(fd, SOL_IP, IP_TOS) == 187);
    assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == 4);
    const unsigned char bytes[3] = {0x83, 0xff, 0xff};
    for (uint32_t length = 1; length <= sizeof(bytes); ++length) {
        assert(!call(__NR_setsockopt, fd, SOL_IP, IP_TOS, (uintptr_t)bytes, length));
        assert(udp_option_get_int(fd, SOL_IP, IP_TOS) == 0x83);
    }
    unsigned char output[8];
    for (uint32_t capacity = 1; capacity <= sizeof(output); ++capacity) {
        memset(output, 0xcc, sizeof(output));
        uint32_t length = capacity;
        assert(!call(__NR_getsockopt, fd, SOL_IP, IP_TOS,
                     (uintptr_t)output, (uintptr_t)&length));
        uint32_t copied = capacity < sizeof(int) ? 1 : sizeof(int);
        int expected = 0x83;
        assert(length == copied && !memcmp(output, &expected, copied));
        for (uint32_t i = copied; i < sizeof(output); ++i) assert(output[i] == 0xcc);
    }
    value = 0;
    assert(call(__NR_setsockopt, fd, SOL_IP, IP_TOS, 0, sizeof(value)) == -LINUX_EFAULT);
    assert(call(__NR_setsockopt, fd, SOL_IP, IP_TOS,
                (uintptr_t)&value, UINT32_MAX) == -LINUX_EINVAL);
    assert(udp_option_get_int(fd, SOL_IP, IP_TOS) == 0x83);
    uint32_t length = 0;
    assert(!call(__NR_getsockopt, fd, SOL_IP, IP_TOS, 0, (uintptr_t)&length));
    assert(!length);
    length = 3;
    assert(call(__NR_getsockopt, fd, SOL_IP, IP_TOS, 0, (uintptr_t)&length) == -LINUX_EFAULT);
    assert(length == 3);
    assert(call(__NR_getsockopt, fd, SOL_IP, IP_TOS, (uintptr_t)&value, 0) == -LINUX_EFAULT);
    length = UINT32_MAX;
    assert(call(__NR_getsockopt, fd, SOL_IP, IP_TOS,
                (uintptr_t)&value, (uintptr_t)&length) == -LINUX_EINVAL);
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_TOS, 0, 0));
    assert(udp_option_get_int(fd, SOL_IP, IP_TOS) == 0);
    assert(udp_option_get_int(fd, SOL_SOCKET, SO_PRIORITY) == 0);
    close_udp(fd);
    current = saved;
    puts("PASS UDP TOS byte/int/empty values, ECN, priority mapping, lengths and rollback");
}

/** @brief Carry socket TOS into a real IPv4 header and retain old helper defaults. */
static void test_udp_tos_wire(void)
{
    int fd = open_socket();
    assert(fd >= 0);
    int index = 3, tos = 0xbb, ttl = 41, pmtu = IP_PMTUDISC_DO;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX, (uintptr_t)&index, sizeof(index)));
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_TOS, (uintptr_t)&tos, sizeof(tos)));
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_TTL, (uintptr_t)&ttl, sizeof(ttl)));
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_MTU_DISCOVER, (uintptr_t)&pmtu, sizeof(pmtu)));
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = swap16(55130),
        .sin_addr.s_addr = swap32(0x0a000302)};
    capture_udp_wire = true;
    udp_wire_length = 0;
    assert(task_udp_send(&files[fd], "tos", 3, 0, (uintptr_t)&peer, sizeof(peer)) == 3);
    const uint8_t *ip = udp_wire_frame + 14;
    assert(udp_wire_ifindex == 3 && udp_wire_length == 45);
    assert(net_get_u16(udp_wire_frame + 12) == ETH_TYPE_IPV4);
    assert(ip[0] == 0x45 && ip[1] == 0xbb && ip[8] == 41 && ip[9] == 17);
    assert(net_get_u16(ip + 2) == 31 && net_get_u16(ip + 6) == 0x4000);
    assert(net_get_u32(ip + 12) == 0x0a00030f && net_get_u32(ip + 16) == 0x0a000302);
    assert(!net_checksum(ip, 20));
    assert(net_get_u16(ip + 22) == 55130 && !memcmp(ip + 28, "tos", 3));
    assert(!fixture_hardware_send_udp_options(NULL, 3, 0, 0x0a000302,
                                               55131, 55130, "old", 3, 37, true));
    assert(ip[1] == 0 && ip[8] == 37 && net_get_u16(ip + 6) == 0x4000 && !net_checksum(ip, 20));
    const uint8_t peer_mac[6] = {2, 0, 0, 0, 1, 3};
    assert(!net_send_udp_to_mac_on(3, peer_mac, 0x0a00030f, 0x0a000302, 55131, 55130,
                                     (const uint8_t *)"old", 3));
    assert(ip[1] == 0 && ip[8] == 64 && !net_get_u16(ip + 6) && !net_checksum(ip, 20));
    capture_udp_wire = false;
    close_udp(fd);
    puts("PASS UDP socket TOS on IPv4 wire, checksum, TTL/DF and legacy helper defaults");
}

/** @brief Restrict freebind to address admission while retaining tuple and route rules. */
static void test_udp_freebind(void)
{
    struct task saved = current;
    current.cap_effective = 0;
    int fd = open_socket(), conflict = open_socket(), wildcard = open_socket();
    assert(fd >= 0 && conflict >= 0 && wildcard >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = swap16(55140),
        .sin_addr.s_addr = swap32(0xc0000263)};
    assert(call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRNOTAVAIL);
    assert(udp_option_get_int(fd, SOL_IP, IP_FREEBIND) == 0);
    int enabled = -1, disabled = 0;
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND, (uintptr_t)&enabled, sizeof(enabled)));
    assert(udp_option_get_int(fd, SOL_IP, IP_FREEBIND) == 1);
    assert(call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND, 0, 0) == -LINUX_EINVAL);
    assert(call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND, 0, sizeof(enabled)) == -LINUX_EFAULT);
    assert(call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND,
                (uintptr_t)&disabled, UINT32_MAX) == -LINUX_EINVAL);
    assert(udp_option_get_int(fd, SOL_IP, IP_FREEBIND) == 1);
    const unsigned char bytes[3] = {2, 0, 0};
    for (uint32_t size = 1; size <= sizeof(bytes); ++size) {
        assert(!call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND, (uintptr_t)bytes, size));
        assert(udp_option_get_int(fd, SOL_IP, IP_FREEBIND) == 1);
        unsigned char output[4] = {0xcc, 0xcc, 0xcc, 0xcc};
        uint32_t length = size;
        assert(!call(__NR_getsockopt, fd, SOL_IP, IP_FREEBIND,
                     (uintptr_t)output, (uintptr_t)&length));
        assert(length == 1 && output[0] == 1 && output[1] == 0xcc);
    }
    uint32_t length = 0;
    assert(!call(__NR_getsockopt, fd, SOL_IP, IP_FREEBIND, 0, (uintptr_t)&length));
    assert(!length);
    length = sizeof(enabled);
    assert(call(__NR_getsockopt, fd, SOL_IP, IP_FREEBIND, 0, (uintptr_t)&length) == -LINUX_EFAULT);
    assert(length == sizeof(enabled));
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND, (uintptr_t)&disabled, sizeof(disabled)));
    assert(call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRNOTAVAIL);
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND, (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_FREEBIND, (uintptr_t)&disabled, sizeof(disabled)));
    assert(udp_option_get_int(fd, SOL_IP, IP_FREEBIND) == 0);
    struct sockaddr_in bound = {0};
    length = sizeof(bound);
    assert(!call(__NR_getsockname, fd, (uintptr_t)&bound, (uintptr_t)&length, 0, 0));
    assert(bound.sin_addr.s_addr == address.sin_addr.s_addr && bound.sin_port == address.sin_port);
    assert(call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EINVAL);
    assert(!call(__NR_setsockopt, conflict, SOL_IP, IP_FREEBIND, (uintptr_t)&enabled, sizeof(enabled)));
    assert(call(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRINUSE);
    struct sockaddr_in any = address;
    any.sin_addr.s_addr = 0;
    assert(call(__NR_bind, wildcard, (uintptr_t)&any, sizeof(any), 0, 0) == -LINUX_EADDRINUSE);
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_REUSEADDR, (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_setsockopt, conflict, SOL_SOCKET, SO_REUSEADDR, (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0));
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = swap16(55141),
        .sin_addr.s_addr = swap32(0x08080808)};
    assert(task_udp_send(&files[fd], "route", 5, 0, (uintptr_t)&peer, sizeof(peer)) == -LINUX_EADDRNOTAVAIL);
    assert(!call(__NR_setsockopt, conflict, SOL_IP, IP_FREEBIND, (uintptr_t)&enabled, sizeof(enabled)));
    assert(task_udp_send(&files[conflict], "route", 5, 0, (uintptr_t)&peer, sizeof(peer)) == -LINUX_EADDRNOTAVAIL);
    int devices[2] = {open_socket(), open_socket()};
    address.sin_port = swap16(55141);
    for (int i = 0; i < 2; ++i) {
        assert(devices[i] >= 0);
        int index = i + 2;
        assert(!call(__NR_setsockopt, devices[i], SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&index, sizeof(index)));
        assert(!call(__NR_setsockopt, devices[i], SOL_IP, IP_FREEBIND,
                     (uintptr_t)&enabled, sizeof(enabled)));
        assert(!call(__NR_bind, devices[i], (uintptr_t)&address, sizeof(address), 0, 0));
    }
    int index = 2;
    assert(!call(__NR_setsockopt, wildcard, SOL_SOCKET, SO_BINDTOIFINDEX, (uintptr_t)&index, sizeof(index)));
    assert(!call(__NR_setsockopt, wildcard, SOL_IP, IP_FREEBIND, (uintptr_t)&enabled, sizeof(enabled)));
    assert(call(__NR_bind, wildcard, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRINUSE);
    close_udp(devices[0]);
    close_udp(devices[1]);
    close_udp(fd);
    close_udp(conflict);
    close_udp(wildcard);
    current = saved;
    puts("PASS UDP freebind address admission, bool/lengths, disable, conflicts, reuse, devices and routing");
}

/** @brief Preserve freebind's creating-network conflicts and low-port owner checks. */
static void test_udp_freebind_owner(void)
{
    struct task saved = current;
    unsigned baseline = allocations;
    struct user_namespace *owner, *sibling;
    struct net_namespace *first, *second;
    assert(!user_namespace_create(&current, &owner));
    assert(!user_namespace_create(&current, &sibling));
    assert(!net_namespace_create(owner, &first));
    assert(!net_namespace_create(owner, &second));
    current.user_ns = owner;
    current.cap_effective = 0;
    current.net_ns = first;
    int fd = open_socket(), conflict = open_socket(), low = open_socket();
    current.net_ns = second;
    int isolated = open_socket();
    current.net_ns = NULL;
    int initial = open_socket();
    assert(fd >= 0 && conflict >= 0 && low >= 0 && isolated >= 0 && initial >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = swap16(55142),
        .sin_addr.s_addr = swap32(0x0a00020f)};
    assert(call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRNOTAVAIL);
    int enabled = 1;
    const int descriptions[] = {fd, conflict, low, isolated, initial};
    for (unsigned i = 0; i < sizeof(descriptions) / sizeof(descriptions[0]); ++i)
        assert(!call(__NR_setsockopt, descriptions[i], SOL_IP, IP_FREEBIND,
                     (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_bind, fd, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_bind, isolated, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(call(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRINUSE);
    address.sin_port = swap16(100);
    assert(call(__NR_bind, low, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EACCES);
    current.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    assert(!call(__NR_bind, low, (uintptr_t)&address, sizeof(address), 0, 0));
    current.net_ns = first;
    assert(call(__NR_bind, initial, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EACCES);
    current.user_ns = sibling;
    address.sin_port = swap16(101);
    assert(call(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EACCES);
    current.user_ns = owner;
    assert(!call(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0));
    current = saved;
    for (unsigned i = 0; i < sizeof(descriptions) / sizeof(descriptions[0]); ++i) close_udp(descriptions[i]);
    net_namespace_put(first);
    net_namespace_put(second);
    user_namespace_put(owner);
    user_namespace_put(sibling);
    assert(allocations == baseline);
    puts("PASS UDP freebind creating-network isolation and privileged-port owner authority");
}

/* Unrelated proc tables stay empty, while the real dispatcher selects scope. */
struct net_socket;
struct net_socket *net_sockets;
void netdev_counters(uint32_t index, struct net_proc_counters *out)
{ (void)index; *out = (struct net_proc_counters){0}; }
void net_arp_proc_emit(struct net_namespace *ns, struct text_stream *stream) { (void)ns; (void)stream; }
__attribute__((weak)) void unix_proc_emit(struct text_stream *stream) { (void)stream; }
uint32_t net_ipv4_routes(struct net_namespace *ns, struct net_ipv4_route *out, uint32_t capacity)
{ (void)ns; (void)out; (void)capacity; return 0; }
uint32_t net_ipv6_routes(struct net_namespace *ns, struct net_ipv6_route *out, uint32_t capacity)
{ (void)ns; (void)out; (void)capacity; return 0; }
#ifndef IPV6_TRANSPORT_FIXTURE
void net_ipv6_transport_proc_emit(struct text_stream *stream, const char *leaf)
{ (void)stream; (void)leaf; }
void net_ipv6_transport_proc_emit_on(struct net_namespace *ns, struct text_stream *stream, const char *leaf)
{ (void)ns; (void)stream; (void)leaf; }
#endif

static void check_proc_socket(const char *leaf, int visible, int hidden)
{
    char output[4096] = {0}, identity[64];
    struct text_stream stream = {.buffer = output, .capacity = sizeof(output) - 1};
    assert(!net_proc_emit(&stream, leaf));
    snprintf(identity, sizeof(identity), " 0 %llu\n", (unsigned long long)files[visible].socket_ino);
    assert(strstr(output, identity));
    snprintf(identity, sizeof(identity), " 0 %llu\n", (unsigned long long)files[hidden].socket_ino);
    assert(!strstr(output, identity));
}

static void test_udp_namespace_bind(void)
{
    unsigned baseline = allocations;
    struct net_namespace *first, *second;
    assert(!net_namespace_create(NULL, &first));
    assert(!net_namespace_create(NULL, &second));
    assert(!first->loopback.up && !first->loopback.config.local_ip);
    enable_loopback(first);
    enable_loopback(second);
    current.net_ns = first;
    int a = open_socket(), sender = open_socket(), conflict = open_socket();
    current.net_ns = second;
    int b = open_socket();
    assert(a >= 0 && b >= 0 && sender >= 0 && conflict >= 0);
    assert(first->references == 4 && second->references == 2);
    assert(task_udp_namespace(&files[a]) == first);
    assert(task_udp_namespace(&files[b]) == second);
    assert(!task_udp_namespace(NULL));
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = swap16(55110),
        .sin_addr.s_addr = swap32(0x7f000001)};
    assert(!call(__NR_bind, a, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_bind, b, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(call(__NR_bind, conflict, (uintptr_t)&address, sizeof(address), 0, 0) == -LINUX_EADDRINUSE);
    assert(task_udp_send(&files[sender], "first", 5, 0, (uintptr_t)&address, sizeof(address)) == 5);
    char data[16];
    struct sockaddr_in source;
    uint32_t size = sizeof(source);
    assert(task_udp_recv(&files[b], data, sizeof(data), 0, 0, 0) == -LINUX_EAGAIN);
    check_proc_socket("udp", b, a);
    current.net_ns = first;
    check_proc_socket("udp", a, b);
    assert(task_udp_recv(&files[a], data, sizeof(data), 0, (uintptr_t)&source, (uintptr_t)&size) == 5);
    assert(!memcmp(data, "first", 5) && source.sin_addr.s_addr == swap32(0x7f000001));
    current.net_ns = NULL;
    net_udp_input(second, 0x7f000001, 0x7f000001, 55112, 55110, "second", 6, NET_IF_LOOPBACK);
    assert(task_udp_recv(&files[a], data, sizeof(data), 0, 0, 0) == -LINUX_EAGAIN);
    assert(task_udp_recv(&files[b], data, sizeof(data), 0, 0, 0) == 6);
    assert(!memcmp(data, "second", 6));
    const char physical[] = "eth0";
    assert(call(__NR_setsockopt, a, SOL_SOCKET, SO_BINDTODEVICE,
                (uintptr_t)physical, sizeof(physical)) == -LINUX_ENODEV);
    struct sockaddr_in hardware = address;
    hardware.sin_addr.s_addr = swap32(0x0a00020f);
    assert(call(__NR_bind, conflict, (uintptr_t)&hardware, sizeof(hardware), 0, 0) == -LINUX_EADDRNOTAVAIL);
    assert(net_interface_next(first, NET_IF_LOOPBACK) == 0);
    struct sockaddr_in alias = {.sin_family = AF_INET, .sin_port = swap16(55113),
        .sin_addr.s_addr = swap32(0x7f000002)};
    assert(!call(__NR_bind, conflict, (uintptr_t)&alias, sizeof(alias), 0, 0));
    assert(task_udp_send(&files[sender], "alias", 5, 0, (uintptr_t)&alias, sizeof(alias)) == 5);
    size = sizeof(source);
    assert(task_udp_recv(&files[conflict], data, sizeof(data), 0,
                         (uintptr_t)&source, (uintptr_t)&size) == 5);
    assert(!memcmp(data, "alias", 5) && source.sin_addr.s_addr == swap32(0x7f000001));
    assert(first->udp_loopback_packets == 2 && second->udp_loopback_packets == 0);
    current.net_ns = first;
    char counters[512] = {0};
    struct text_stream stream = {.buffer = counters, .capacity = sizeof(counters) - 1};
    assert(!net_proc_emit(&stream, "dev"));
    assert(strstr(counters, "    lo: 66 2 ") && !strstr(counters, "eth"));
    first->loopback.up = false;
    assert(task_udp_send(&files[sender], "down", 4, 0, (uintptr_t)&address, sizeof(address)) == -LINUX_ENETDOWN);
    assert(task_udp_available(&files[a]) == 0 && first->udp_loopback_packets == 2);
    first->loopback.up = true;
    const char device[] = "lo";
    assert(!call(__NR_setsockopt, a, SOL_SOCKET, SO_BINDTODEVICE, (uintptr_t)device, sizeof(device)));
    assert(!call(__NR_setsockopt, b, SOL_SOCKET, SO_BINDTODEVICE, (uintptr_t)device, sizeof(device)));
    net_udp_device_detached(first, NET_IF_LOOPBACK);
    assert(udp_from_file(&files[a])->error == LINUX_ENETDOWN);
    assert(!udp_from_file(&files[b])->error);
    current.net_ns = first;
    int first_wildcard = open_socket();
    current.net_ns = second;
    int second_wildcard = open_socket();
    current.net_ns = NULL;
    int initial = open_socket();
    assert(first_wildcard >= 0 && second_wildcard >= 0 && initial >= 0);
    address.sin_addr.s_addr = 0;
    address.sin_port = swap16(55114);
    /* Wildcard endpoints share the port while physical ingress stays initial. */
    assert(!call(__NR_bind, initial, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_bind, first_wildcard, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_bind, second_wildcard, (uintptr_t)&address, sizeof(address), 0, 0));
    uint8_t packet[32] = {0};
    net_put_u32(packet + 12, 0x0a000202);
    net_put_u32(packet + 16, 0x0a00020f);
    net_put_u16(packet + 20, 55112);
    net_put_u16(packet + 22, 55114);
    net_put_u16(packet + 24, 12);
    memcpy(packet + 28, "wire", 4);
    current.net_ns = first;
    net_handle_udp_on(NULL, 2, packet, sizeof(packet), 20, 0x0a000202, NULL);
    assert(task_udp_recv(&files[initial], data, sizeof(data), 0, 0, 0) == 4);
    assert(!memcmp(data, "wire", 4));
    assert(!task_udp_available(&files[first_wildcard]) && !task_udp_available(&files[second_wildcard]));
    assert(!call(__NR_setsockopt, initial, SOL_SOCKET, SO_BINDTODEVICE,
                 (uintptr_t)physical, sizeof(physical)));
    net_udp_device_detached(NULL, 2);
    assert(udp_from_file(&files[initial])->error == LINUX_ENETDOWN);
    assert(!udp_from_file(&files[first_wildcard])->error && !udp_from_file(&files[second_wildcard])->error);
    close_udp(initial);
    close_udp(first_wildcard);
    close_udp(second_wildcard);
    current.net_ns = NULL;
    net_namespace_put(first);
    net_namespace_put(second);
    assert(first->references == 3 && second->references == 1);
    close_udp(sender);
    close_udp(conflict);
    assert(first->references == 1);
    close_udp(a);
    close_udp(b);
    assert(allocations == baseline);
    puts("PASS UDP creating-net bind, delivery, OFD scope, proc, down-lo, detach and references");
}

static void test_udp_namespace_failures_and_owner(int domain)
{
    unsigned baseline = allocations;
    struct task saved = current;
    struct user_namespace *owner, *sibling;
    assert(!user_namespace_create(&current, &owner));
    assert(!user_namespace_create(&current, &sibling));
    struct net_namespace *ns;
    assert(!net_namespace_create(owner, &ns));
    enable_loopback(ns);
    current.net_ns = ns;
    current.user_ns = owner;
    current.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    unsigned before_socket = allocations;
    allocation_fail_after = 0;
    assert((int)call(__NR_socket, domain, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0) == -LINUX_ENOMEM);
    allocation_fail_after = -1;
    assert(ns->references == 1 && allocations == before_socket);
    fail_fd = true;
    assert((int)call(__NR_socket, domain, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0) == -LINUX_EMFILE);
    fail_fd = false;
    assert(ns->references == 1 && allocations == before_socket);
    int local = (int)call(__NR_socket, domain, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    current.net_ns = NULL;
    int initial = (int)call(__NR_socket, domain, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    current.net_ns = ns;
    int denied = (int)call(__NR_socket, domain, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    int no_cap = (int)call(__NR_socket, domain, SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
    assert(local >= 0 && initial >= 0 && denied >= 0 && no_cap >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = swap16(100),
        .sin_addr.s_addr = swap32(0x7f000001)};
    struct sockaddr_in6 address6 = {.sin6_family = AF_INET6, .sin6_port = address.sin_port,
        .sin6_addr = {.s6_addr = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}}};
    void *bind_address = domain == AF_INET6 ? (void *)&address6 : (void *)&address;
    uint32_t bind_length = domain == AF_INET6 ? sizeof(address6) : sizeof(address);
    assert(!call(__NR_bind, local, (uintptr_t)bind_address, bind_length, 0, 0));
    assert(call(__NR_bind, initial, (uintptr_t)bind_address, bind_length, 0, 0) == -LINUX_EACCES);
    current.user_ns = sibling;
    address.sin_port = address6.sin6_port = swap16(101);
    assert(call(__NR_bind, denied, (uintptr_t)bind_address, bind_length, 0, 0) == -LINUX_EACCES);
    current.user_ns = owner;
    current.cap_effective = 0;
    assert(call(__NR_bind, no_cap, (uintptr_t)bind_address, bind_length, 0, 0) == -LINUX_EACCES);
    int index = NET_IF_LOOPBACK;
    assert(!call(__NR_setsockopt, local, SOL_SOCKET, SO_BINDTOIFINDEX,
                 (uintptr_t)&index, sizeof(index)));
    assert(!call(__NR_setsockopt, initial, SOL_SOCKET, SO_BINDTOIFINDEX,
                 (uintptr_t)&index, sizeof(index)));
    index = 0;
    current.cap_effective = 1ULL << CAP_NET_RAW;
    current.user_ns = sibling;
    assert(call(__NR_setsockopt, local, SOL_SOCKET, SO_BINDTOIFINDEX,
                (uintptr_t)&index, sizeof(index)) == -LINUX_EPERM);
    current.user_ns = owner;
    assert(!call(__NR_setsockopt, local, SOL_SOCKET, SO_BINDTOIFINDEX,
                 (uintptr_t)&index, sizeof(index)));
    assert(call(__NR_setsockopt, initial, SOL_SOCKET, SO_BINDTOIFINDEX,
                (uintptr_t)&index, sizeof(index)) == -LINUX_EPERM);
    current = saved;
    close_udp(local);
    close_udp(initial);
    close_udp(denied);
    close_udp(no_cap);
    net_namespace_put(ns);
    assert(owner->references == 1 && sibling->references == 1);
    user_namespace_put(owner);
    user_namespace_put(sibling);
    assert(allocations == baseline);
    printf("PASS UDP family %d owner CAP_NET_BIND_SERVICE and ENOMEM/EMFILE rollback\n", domain);
}

/** @brief Exercise IPv4 options through Linux entry points and received metadata. */
static void test_ipv4_packet_options(void)
{
    int sender = open_socket(), receiver = open_socket();
    assert(sender >= 0 && receiver >= 0);
    int enabled = 1;
    assert(!call(__NR_setsockopt, receiver, SOL_IP, IP_PKTINFO,
                 (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_setsockopt, receiver, SOL_IP, IP_RECVTTL,
                 (uintptr_t)&enabled, sizeof(enabled)));
    int ttl = 253;
    assert(!call(__NR_setsockopt, sender, SOL_IP, IP_TTL,
                 (uintptr_t)&ttl, sizeof(ttl)));
    int value = 0;
    uint32_t size = sizeof(value);
    assert(!call(__NR_getsockopt, sender, SOL_IP, IP_TTL,
                 (uintptr_t)&value, (uintptr_t)&size));
    assert(value == 253 && size == sizeof(value));
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = swap16(55120),
        .sin_addr.s_addr = swap32(0x7f000001)};
    assert(!call(__NR_bind, receiver, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(task_udp_send(&files[sender], "ttl", 3, 0, (uintptr_t)&address, sizeof(address)) == 3);
    struct net_udp_rx_info info = {0};
    char data[8];
    assert(task_udp_recv_ex(&files[receiver], data, sizeof(data), MSG_PEEK,
                            NULL, NULL, &info) == 3);
    assert(!memcmp(data, "ttl", 3) && info.pktinfo && info.hoplimit);
    assert(info.ifindex == NET_IF_LOOPBACK && info.hops == 253);
    assert(udp6_unmap(&info.destination) == 0x7f000001);
    assert(task_udp_recv_ex(&files[receiver], data, sizeof(data), 0, NULL, NULL, &info) == 3);
    ttl = 0;
    assert(call(__NR_setsockopt, sender, SOL_IP, IP_TTL,
                (uintptr_t)&ttl, sizeof(ttl)) == -LINUX_EINVAL);
    ttl = -1;
    assert(!call(__NR_setsockopt, sender, SOL_IP, IP_TTL,
                 (uintptr_t)&ttl, sizeof(ttl)));
    size = sizeof(value);
    assert(!call(__NR_getsockopt, sender, SOL_IP, IP_TTL,
                 (uintptr_t)&value, (uintptr_t)&size) && value == 64);
    unsigned char multicast_ttl = 255;
    assert(!call(__NR_setsockopt, sender, SOL_IP, IP_MULTICAST_TTL,
                 (uintptr_t)&multicast_ttl, sizeof(multicast_ttl)));
    ttl = 256;
    assert(call(__NR_setsockopt, sender, SOL_IP, IP_MULTICAST_TTL,
                (uintptr_t)&ttl, sizeof(ttl)) == -LINUX_EINVAL);
    size = sizeof(value);
    assert(!call(__NR_getsockopt, sender, SOL_IP, IP_MULTICAST_TTL,
                 (uintptr_t)&value, (uintptr_t)&size) && value == 255);
    assert(call(__NR_setsockopt, sender, SOL_IP, IP_TTL, 1, sizeof(ttl)) == -LINUX_EFAULT);
    assert(call(__NR_setsockopt, sender, SOL_IP, IP_RECVTTL,
                (uintptr_t)&ttl, 0) == -LINUX_EINVAL);
    close_udp(sender);
    close_udp(receiver);
    loopback_bytes = loopback_packets = 0;
    puts("PASS IPv4 UDP options, loopback TTL, packet metadata and invalid option rollback");
}

/** @brief Check IPv4 group subscriptions, fanout, all-groups policy and release. */
static void test_ipv4_multicast_membership(void)
{
    int first = open_socket(), second = open_socket();
    int enabled = 1;
    assert(!call(__NR_setsockopt, first, SOL_SOCKET, SO_REUSEADDR, (uintptr_t)&enabled, sizeof(enabled)));
    assert(!call(__NR_setsockopt, second, SOL_SOCKET, SO_REUSEADDR, (uintptr_t)&enabled, sizeof(enabled)));
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = swap16(5353)};
    assert(!call(__NR_bind, first, (uintptr_t)&address, sizeof(address), 0, 0));
    assert(!call(__NR_bind, second, (uintptr_t)&address, sizeof(address), 0, 0));
    struct ip_mreqn group = {.imr_multiaddr.s_addr = swap32(0xe00000fb), .imr_ifindex = 2};
    assert(!call(__NR_setsockopt, first, SOL_IP, IP_ADD_MEMBERSHIP, (uintptr_t)&group, sizeof(group)));
    assert(call(__NR_setsockopt, first, SOL_IP, IP_ADD_MEMBERSHIP,
                (uintptr_t)&group, sizeof(group)) == -LINUX_EADDRINUSE);
    net_udp_input_ex(NULL, 0x0a000202, 0xe00000fb, 5353, 5353, "mdns", 4, 2, 255);
    assert(task_udp_available(&files[first]) == 4 && task_udp_available(&files[second]) == 4);
    char bytes[8];
    struct net_udp_rx_info info;
    assert(task_udp_recv_ex(&files[first], bytes, sizeof(bytes), 0, NULL, NULL, &info) == 4);
    assert(info.hops == 255 && info.ifindex == 2);
    assert(task_udp_recv(&files[second], bytes, sizeof(bytes), 0, 0, 0) == 4);
    enabled = 0;
    assert(!call(__NR_setsockopt, second, SOL_IP, IP_MULTICAST_ALL, (uintptr_t)&enabled, sizeof(enabled)));
    net_udp_input_ex(NULL, 0x0a000202, 0xe00000fb, 5353, 5353, "mdns", 4, 2, 255);
    assert(task_udp_available(&files[first]) == 4 && !task_udp_available(&files[second]));
    assert(task_udp_recv(&files[first], bytes, sizeof(bytes), 0, 0, 0) == 4);
    assert(!call(__NR_setsockopt, first, SOL_IP, IP_DROP_MEMBERSHIP, (uintptr_t)&group, sizeof(group)));
    assert(call(__NR_setsockopt, first, SOL_IP, IP_DROP_MEMBERSHIP,
                (uintptr_t)&group, sizeof(group)) == -LINUX_EADDRNOTAVAIL);
    net_udp_input_ex(NULL, 0x0a000202, 0xe00000fb, 5353, 5353, "none", 4, 2, 255);
    assert(!task_udp_available(&files[first]) && !task_udp_available(&files[second]));
    group.imr_multiaddr.s_addr = swap32(0x0a000202);
    assert(call(__NR_setsockopt, first, SOL_IP, IP_ADD_MEMBERSHIP,
                (uintptr_t)&group, sizeof(group)) == -LINUX_EINVAL);
    close_udp(first);
    close_udp(second);
    puts("PASS IPv4 multicast membership, fanout, policy, leave and validation");
}

/** @brief Check numeric device binding, lengths, permissions and creating scope. */
static void test_udp_interface_index(void)
{
    struct task saved = current;
    struct net_namespace *other;
    assert(!net_namespace_create(NULL, &other));
    for (unsigned family = 0; family < 2; ++family) {
        current = saved;
        current.cap_effective &= ~(1ULL << CAP_NET_RAW);
        int fd = (int)call(__NR_socket, family ? AF_INET6 : AF_INET,
                           SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
        assert(fd >= 0);
        int index = 2;
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&index, sizeof(index)));
        current.net_ns = other;
        int selected = -1;
        uint32_t length = sizeof(selected);
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&selected, (uintptr_t)&length));
        assert(selected == 2 && length == sizeof(selected));
        char name[NET_IF_NAME_LEN];
        length = sizeof(name);
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_BINDTODEVICE,
                     (uintptr_t)name, (uintptr_t)&length));
        assert(!strcmp(name, "eth0"));
        index = 0;
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                    (uintptr_t)&index, sizeof(index)) == -LINUX_EPERM);
        current.cap_effective |= 1ULL << CAP_NET_RAW;
        index = -1;
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                    (uintptr_t)&index, sizeof(index)) == -LINUX_EINVAL);
        index = 99;
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                    (uintptr_t)&index, 3) == -LINUX_EINVAL);
        assert(call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                    0, sizeof(index)) == -LINUX_EFAULT);
        length = sizeof(selected);
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&selected, (uintptr_t)&length));
        assert(selected == 2);
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&index, sizeof(index)));
        unsigned char short_value[2] = {0xcc, 0xdd};
        length = 1;
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)short_value, (uintptr_t)&length));
        assert(length == 1 && short_value[0] == 99 && short_value[1] == 0xdd);
        length = 0;
        assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     0, (uintptr_t)&length));
        assert(!length);
        length = UINT32_MAX;
        assert(call(__NR_getsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                    (uintptr_t)&selected, (uintptr_t)&length) == -LINUX_EINVAL);
        index = 0;
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&index, sizeof(index)));
        close_udp(fd);
    }
    current = saved;
    assert(other->references == 1);
    net_namespace_put(other);
    puts("PASS numeric device binding, creating network, permissions, stale indices and user lengths");
}

/** @brief Check network-order unicast selection without receive device binding. */
static void test_udp_unicast_interface(void)
{
    struct task saved = current;
    struct net_namespace *isolated;
    assert(!net_namespace_create(NULL, &isolated));
    current.cap_effective = 0;
    for (unsigned family = 0; family < 2; ++family) {
        current.net_ns = NULL;
        int fd = (int)call(__NR_socket, family ? AF_INET6 : AF_INET,
                           SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
        assert(fd >= 0);
        int level = family ? SOL_IPV6 : SOL_IP;
        int option = family ? IPV6_UNICAST_IF : IP_UNICAST_IF;
        uint32_t selected = swap32(2), value = 0, length = sizeof(value);
        assert(!call(__NR_setsockopt, fd, level, option, (uintptr_t)&selected, sizeof(selected)));
        current.net_ns = isolated;
        assert(!call(__NR_getsockopt, fd, level, option, (uintptr_t)&value, (uintptr_t)&length));
        assert(value == selected && length == sizeof(value));
        assert(udp_from_file(&files[fd])->ifindex == 0);
        selected = swap32(99);
        assert(call(__NR_setsockopt, fd, level, option, (uintptr_t)&selected,
                    sizeof(selected)) == -LINUX_EADDRNOTAVAIL);
        selected = swap32(2);
        assert(call(__NR_setsockopt, fd, level, option, (uintptr_t)&selected, 3) == -LINUX_EINVAL);
        assert(call(__NR_setsockopt, fd, level, option, (uintptr_t)&selected, 5) == -LINUX_EINVAL);
        assert(call(__NR_setsockopt, fd, level, option, 1, sizeof(selected)) == -LINUX_EFAULT);
        int bound = NET_IF_LOOPBACK;
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&bound, sizeof(bound)));
        assert(call(__NR_setsockopt, fd, level, option, (uintptr_t)&selected,
                    sizeof(selected)) == -LINUX_EINVAL);
        selected = 0;
        assert(!call(__NR_setsockopt, fd, level, option, (uintptr_t)&selected, sizeof(selected)));
        current.cap_effective = 1ULL << CAP_NET_RAW;
        bound = 0;
        assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX,
                     (uintptr_t)&bound, sizeof(bound)));
        close_udp(fd);
        current.cap_effective = 0;
        fd = (int)call(__NR_socket, family ? AF_INET6 : AF_INET,
                       SOCK_DGRAM | SOCK_NONBLOCK, 0, 0, 0);
        selected = swap32(2);
        current.net_ns = NULL;
        assert(call(__NR_setsockopt, fd, level, option, (uintptr_t)&selected,
                    sizeof(selected)) == -LINUX_EADDRNOTAVAIL);
        close_udp(fd);
    }
    current = saved;
    int sender = open_socket(), receiver = open_socket();
    uint32_t selected = swap32(2);
    assert(!call(__NR_setsockopt, sender, SOL_IP, IP_UNICAST_IF, (uintptr_t)&selected, sizeof(selected)));
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = swap16(55131),
        .sin_addr.s_addr = swap32(0x7f000001)};
    assert(!call(__NR_bind, receiver, (uintptr_t)&local, sizeof(local), 0, 0));
    assert(task_udp_send(&files[sender], "uif", 3, 0, (uintptr_t)&local, sizeof(local)) == -LINUX_ENETUNREACH);
    struct net_udp_tx_info override = {.ifindex = NET_IF_LOOPBACK, .ttl = -1, .hops = -1};
    assert(task_udp_send_ex(&files[sender], "uif", 3, 0, (uintptr_t)&local, sizeof(local), &override) == 3);
    char bytes[4];
    assert(task_udp_recv(&files[receiver], bytes, sizeof(bytes), 0, 0, 0) == 3);
    selected = swap32(NET_IF_LOOPBACK);
    assert(!call(__NR_setsockopt, sender, SOL_IP, IP_UNICAST_IF, (uintptr_t)&selected, sizeof(selected)));
    assert(task_udp_send(&files[sender], "uif", 3, 0, (uintptr_t)&local, sizeof(local)) == 3);
    assert(task_udp_recv(&files[receiver], bytes, sizeof(bytes), 0, 0, 0) == 3);
    close_udp(sender);
    close_udp(receiver);
    net_namespace_put(isolated);
    loopback_bytes = loopback_packets = 0;
    puts("PASS UDP unicast interface byte order, creating network, validation and send override");
}

/** @brief Require the DNS socket error option and independent nonblocking queue. */
static void test_udp_receive_error_option(void)
{
    int fd = open_socket();
    int enabled = 1;
    assert(!call(__NR_setsockopt, fd, SOL_IP, 11, (uintptr_t)&enabled, sizeof(enabled)));
    enabled = -1;
    uint32_t size = sizeof(enabled);
    assert(!call(__NR_getsockopt, fd, SOL_IP, 11, (uintptr_t)&enabled, (uintptr_t)&size));
    assert(enabled == 1 && size == sizeof(enabled));
    char data[16];
    assert(task_udp_recv(&files[fd], data, sizeof(data), MSG_ERRQUEUE, 0, 0) == -LINUX_EAGAIN);
    close_udp(fd);
}

#ifndef IPV6_TRANSPORT_FIXTURE
/** @brief Deliver real ICMP errors and verify queue ownership, metadata and cleanup. */
static void test_udp_icmp_error_queue(void)
{
    uint64_t capabilities = current.cap_effective;
    current.cap_effective |= 1ULL << CAP_NET_RAW;
    int fd = open_socket(), enabled = 1;
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = swap16(55131),
        .sin_addr.s_addr = swap32(0x0a00020f)};
    assert(!call(__NR_bind, fd, (uintptr_t)&local, sizeof(local), 0, 0));
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_RECVERR, (uintptr_t)&enabled, sizeof(enabled)));
    struct net_namespace *other;
    assert(!net_namespace_create(NULL, &other));
    current.net_ns = other;
    int isolated = open_socket();
    struct sockaddr_in any = {.sin_family = AF_INET, .sin_port = local.sin_port};
    assert(!call(__NR_bind, isolated, (uintptr_t)&any, sizeof(any), 0, 0));
    assert(!call(__NR_setsockopt, isolated, SOL_IP, IP_RECVERR, (uintptr_t)&enabled, sizeof(enabled)));
    current.net_ns = NULL;
    uint8_t frame[14 + 20 + 8 + 20 + 8 + 4] = {0};
    uint8_t *ip = frame + 14, *icmp = ip + 20, *quote = icmp + 8;
    ip[0] = quote[0] = 0x45;
    ip[8] = quote[8] = 64;
    ip[9] = 1; quote[9] = 17;
    net_put_u16(ip + 2, sizeof(frame) - 14);
    net_put_u32(ip + 12, 0x0a000202); net_put_u32(ip + 16, 0x0a00020f);
    net_put_u16(ip + 10, net_checksum(ip, 20));
    icmp[0] = 3; icmp[1] = 3;
    net_put_u16(quote + 2, 32);
    net_put_u32(quote + 12, 0x0a00020f); net_put_u32(quote + 16, 0x0a000203);
    net_put_u16(quote + 10, net_checksum(quote, 20));
    net_put_u16(quote + 20, 55131); net_put_u16(quote + 22, 53);
    net_put_u16(quote + 24, 12); memcpy(quote + 28, "dns!", 4);
    net_put_u16(icmp + 2, net_checksum(icmp, 40));
    unsigned retained = allocations;
    struct udp_socket unmatched = {.port = 55131, .local = 0x0a000299,
        .bound = true, .registry_next = sockets};
    sockets = &unmatched;
    udp_epoll_error_notifications = 0;
    udp_epoll_last_error_source = 0;
    udp_epoll_error_ready_at_notification = false;
    net_handle_ipv4_on(NULL, 2, frame, sizeof(frame), NULL, NULL, NULL);
    sockets = unmatched.registry_next;
    assert(udp_epoll_error_notifications == 1);
    assert(udp_epoll_last_error_source == (uintptr_t)files[fd].aux);
    assert(udp_epoll_error_ready_at_notification);
    assert(task_udp_poll(&files[fd], 0) & POLLERR);
    assert(!(task_udp_poll(&files[isolated], 0) & POLLERR));
    char bytes[8] = {0};
    struct sockaddr_storage destination;
    uint32_t size;
    struct net_udp_rx_info info;
    int error = 0; size = sizeof(error);
    assert(!call(__NR_getsockopt, fd, SOL_SOCKET, SO_ERROR, (uintptr_t)&error, (uintptr_t)&size));
    assert(error == LINUX_ECONNREFUSED && (task_udp_poll(&files[fd], 0) & POLLERR));
    assert(task_udp_recv_ex(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE | MSG_PEEK,
                            &destination, &size, &info) == 4);
    assert(info.error_queue && info.ipv4 && !memcmp(bytes, "dns!", 4));
    assert(info.extended.error.ee_errno == LINUX_ECONNREFUSED);
    assert(info.extended.error.ee_origin == SO_EE_ORIGIN_ICMP);
    assert(info.extended.error.ee_type == 3 && info.extended.error.ee_code == 3);
    const struct sockaddr_in *offender = (const void *)&info.extended.offender;
    const struct sockaddr_in *to = (const void *)&destination;
    assert(offender->sin_family == AF_INET && offender->sin_addr.s_addr == swap32(0x0a000202));
    assert(size == sizeof(*to) && to->sin_addr.s_addr == swap32(0x0a000203) && to->sin_port == swap16(53));
    assert(task_udp_recv(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE, 0, 0) == -LINUX_EAGAIN);
    assert(!(task_udp_poll(&files[fd], 0) & POLLERR) && allocations == retained);
    /* Corrupt checksums and wrong ingress links cannot inject errors. */
    icmp[2] ^= 1;
    net_handle_ipv4_on(NULL, 2, frame, sizeof(frame), NULL, NULL, NULL);
    assert(!(task_udp_poll(&files[fd], 0) & POLLERR));
    icmp[2] ^= 1;
    int index = 3;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX, (uintptr_t)&index, sizeof(index)));
    net_handle_ipv4_on(NULL, 2, frame, sizeof(frame), NULL, NULL, NULL);
    assert(!(task_udp_poll(&files[fd], 0) & POLLERR));
    index = 0;
    assert(!call(__NR_setsockopt, fd, SOL_SOCKET, SO_BINDTOIFINDEX, (uintptr_t)&index, sizeof(index)));
    allocation_fail_after = 0;
    net_handle_ipv4_on(NULL, 2, frame, sizeof(frame), NULL, NULL, NULL);
    allocation_fail_after = -1;
    assert(allocations == retained && (task_udp_poll(&files[fd], 0) & POLLERR));
    assert(task_udp_recv(&files[fd], bytes, sizeof(bytes), MSG_ERRQUEUE, 0, 0) == -LINUX_EAGAIN);
    /* Disabling error delivery frees records while preserving pending SO_ERROR. */
    net_handle_ipv4_on(NULL, 2, frame, sizeof(frame), NULL, NULL, NULL);
    enabled = 0;
    assert(!call(__NR_setsockopt, fd, SOL_IP, IP_RECVERR, (uintptr_t)&enabled, sizeof(enabled)));
    assert(allocations == retained && (task_udp_poll(&files[fd], 0) & POLLERR));
    close_udp(fd);
    close_udp(isolated);
    assert(other->references == 1);
    net_namespace_put(other);
    current.cap_effective = capabilities;
    puts("PASS IPv4 ICMP error queue, original destination, PEEK consumption, SO_ERROR and OOM cleanup");
}
#endif

int main(void)
{
    test_udp_unicast_interface();
    test_udp_receive_error_option();
#ifndef IPV6_TRANSPORT_FIXTURE
    test_udp_icmp_error_queue();
#endif
    current.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    current.euid = 1234;
    test_udp_priority();
    test_udp_priority_owner();
    test_udp_tos();
    test_udp_tos_wire();
    test_udp_freebind();
    test_udp_freebind_owner();
    test_udp_interface_index();
    test_ipv4_packet_options();
    test_ipv4_multicast_membership();
    test_udp_namespace_bind();
    test_udp_namespace_failures_and_owner(AF_INET);
    test_udp_device_local_delivery();
    int a = open_socket(), b = open_socket();
    assert(a >= 0 && b >= 0 && a != b);
    const char secondary[] = "eth1";
    assert(call(__NR_setsockopt, a, SOL_SOCKET, SO_BINDTODEVICE,
                (uintptr_t)secondary, sizeof(secondary)) == 0);
    char selected[16] = {0};
    uint32_t selected_size = sizeof(selected);
    assert(call(__NR_getsockopt, a, SOL_SOCKET, SO_BINDTODEVICE,
                (uintptr_t)selected, (uintptr_t)&selected_size) == 0);
    assert(selected_size == sizeof(secondary) && !strcmp(selected, secondary));
    assert(call(__NR_setsockopt, a, SOL_SOCKET, SO_BINDTODEVICE, (uintptr_t)"", 1) == -LINUX_EPERM);
    current.cap_effective |= 1ULL << CAP_NET_RAW;
    assert(call(__NR_setsockopt, a, SOL_SOCKET, SO_BINDTODEVICE, (uintptr_t)"", 1) == 0);
    assert(files[a].fd_flags == 1 && (files[a].flags & RELIEFOS_O_NONBLOCK));
    struct sockaddr_in dest = {.sin_family = AF_INET, .sin_port = swap16(55000),
                               .sin_addr = {.s_addr = swap32(0x7f000001)}};
    assert(call(__NR_bind, b, (uintptr_t)&dest, sizeof(dest), 0, 0) == 0);
    assert(call(__NR_bind, a, (uintptr_t)&dest, sizeof(dest), 0, 0) == -LINUX_EADDRINUSE);
    assert(call(__NR_connect, a, (uintptr_t)&dest, sizeof(dest), 0, 0) == 0);
    char text[16] = {0};
    assert(task_udp_recv(&files[b], text, sizeof(text), 0, 0, 0) == -LINUX_EAGAIN);
    assert(task_udp_send(&files[a], "hello", 5, 0, 0, 0) == 5);
    char proc[2048] = {0}, identity[64];
    struct text_stream stream = {.buffer = proc, .capacity = sizeof(proc) - 1};
    net_udp_proc_emit(NULL, &stream);
    snprintf(identity, sizeof(identity), " 1234 0 %llu\n", (unsigned long long)files[b].socket_ino);
    assert(strstr(proc, "0100007f:d6d8") && strstr(proc, "00000000:00000005"));
    assert(files[b].socket_ino && strstr(proc, identity));
    memset(proc, 0, sizeof(proc));
    stream = (struct text_stream){.buffer = proc, .capacity = sizeof(proc) - 1};
    net_loopback_proc_emit(NULL, &stream);
    assert(!strcmp(proc, "    lo: 33 1 0 0 0 0 0 0 33 1 0 0 0 0 0 0\n"));
    assert(task_udp_poll(&files[b], POLLIN | POLLOUT) == (POLLIN | POLLOUT));
    assert(task_udp_recv(&files[b], text, 2, MSG_PEEK | MSG_TRUNC, 0, 0) == 5);
    assert(!memcmp(text, "he", 2));
    struct sockaddr_in source;
    uint32_t size = sizeof(source);
    assert(task_udp_recv(&files[b], text, sizeof(text), 0, (uintptr_t)&source, (uintptr_t)&size) == 5);
    assert(source.sin_family == AF_INET && source.sin_addr.s_addr == swap32(0x7f000001));
    assert(task_udp_recv(&files[b], text, sizeof(text), 0, 0, 0) == -LINUX_EAGAIN);
    assert(task_udp_send(&files[a], "", 0, 0, 0, 0) == 0);
    assert(task_udp_poll(&files[b], POLLIN) == POLLIN);
    assert(task_udp_recv(&files[b], text, 0, 0, 0, 0) == 0);
    assert(task_udp_poll(&files[b], POLLIN) == 0);
    int64_t timeout[2] = {0, 1000};
    assert(call(__NR_setsockopt, b, SOL_SOCKET, SO_RCVTIMEO, (uintptr_t)timeout, sizeof(timeout)) == 0);
    size = sizeof(timeout);
    assert(call(__NR_getsockopt, b, SOL_SOCKET, SO_RCVTIMEO, (uintptr_t)timeout, (uintptr_t)&size) == 0);
    assert(timeout[0] == 0 && timeout[1] == 1000000 / RELIEFNT_TICK_HZ);
    files[b].flags &= ~RELIEFOS_O_NONBLOCK;
    assert(task_udp_recv(&files[b], text, sizeof(text), 0, 0, 0) == KERNEL_SYSCALL_BLOCKED);
    ++ticks;
    assert(task_udp_recv(&files[b], text, sizeof(text), 0, 0, 0) == -LINUX_EAGAIN);
    current.socket_io_deadline = 0;
    current.socket_io_timed = false;
    int64_t negative_timeout[2] = {-1, 500000};
    assert(call(__NR_setsockopt, b, SOL_SOCKET, SO_RCVTIMEO,
                (uintptr_t)negative_timeout, sizeof(negative_timeout)) == 0);
    size = sizeof(negative_timeout);
    assert(call(__NR_getsockopt, b, SOL_SOCKET, SO_RCVTIMEO,
                (uintptr_t)negative_timeout, (uintptr_t)&size) == 0);
    assert(negative_timeout[0] == 0 && negative_timeout[1] == 0);
    unsigned sleeps_before = sleeps;
    assert(task_udp_recv(&files[b], text, sizeof(text), 0, 0, 0) == -LINUX_EAGAIN);
    assert(current.socket_io_timed && sleeps == sleeps_before);
    files[b].flags |= RELIEFOS_O_NONBLOCK;
    assert(call(__NR_setsockopt, b, SOL_SOCKET, SO_SNDTIMEO, (uintptr_t)timeout, sizeof(timeout)) == -LINUX_ENOPROTOOPT);
    assert(call(__NR_getsockopt, b, SOL_SOCKET, SO_SNDTIMEO, (uintptr_t)timeout, (uintptr_t)&size) == -LINUX_ENOPROTOOPT);
    int value = -1;
    size = 4;
    assert(call(__NR_getsockopt, a, SOL_SOCKET, SO_TYPE, (uintptr_t)&value, (uintptr_t)&size) == 0);
    assert(value == SOCK_DGRAM && size == 4);
    assert(call(__NR_getsockopt, a, SOL_SOCKET, 99999, (uintptr_t)&value, (uintptr_t)&size) == -LINUX_ENOPROTOOPT);
    assert(call(__NR_bind, a, 1, 16, 0, 0) == -LINUX_EFAULT);
    assert(task_udp_send(&files[a], text, 1473, 0, 0, 0) == -LINUX_EMSGSIZE);
    for (unsigned i = 0; i < 100; ++i) assert(task_udp_send(&files[a], "x", 1, 0, 0, 0) == 1);
    assert(udp_from_file(&files[b])->queued == UDP_QUEUE_LENGTH);
    int extra[70];
    for (unsigned i = 0; i < 70; ++i) {
        extra[i] = open_socket();
        assert(extra[i] >= 0);
    }
    for (unsigned i = 0; i < 70; ++i) task_udp_release(&files[extra[i]]);
    task_udp_release(&files[a]); task_udp_release(&files[b]);
    assert(!sockets);
    assert(!allocations);
    puts("PASS UDP bind, connect, datagram boundaries, source address, truncation/peek, zero length, options and cleanup");
    return 0;
}

void net_interface_counters(struct net_namespace *ns, uint32_t index, struct net_proc_counters *out)
{ (void)ns; netdev_counters(index, out); }
