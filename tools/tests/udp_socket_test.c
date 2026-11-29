#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <reliefnt/net_namespace.h>
#include "../../net/socket/udp.c"
#include "../../net/interface/socket.c"
#include "../../net/utility.c"
/* Keep hardware receive parsing real alongside controlled transmit routing. */
#define net_ipv4_send_udp_on fixture_hardware_send_udp_on
#define net_ipv4_send_udp fixture_hardware_send_udp
#include "../../net/ipv4/udp.c"
#undef net_ipv4_send_udp
#undef net_ipv4_send_udp_on

static struct task current;
static struct task_file files[80];
static unsigned allocations;
static int allocation_fail_after = -1;
static bool fail_fd;
static unsigned sleeps;
static uint64_t ticks = 100;
struct task *sched_current_task(void) { return &current; }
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

/* Unrelated proc tables stay empty, while the real dispatcher selects scope. */
struct net_socket;
struct net_socket *net_sockets;
void netdev_counters(uint32_t index, struct net_proc_counters *out)
{ (void)index; *out = (struct net_proc_counters){0}; }
void net_arp_proc_emit(struct text_stream *stream) { (void)stream; }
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
    net_handle_udp_on(2, packet, sizeof(packet), 20, 0x0a000202, NULL);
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

int main(void)
{
    current.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    current.euid = 1234;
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
