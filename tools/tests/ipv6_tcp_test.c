/* Exercise TCP's real socket, input and output state machines over a deferred link. */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "../../net/internal.h"
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/proc_stats.h>

struct net_socket *net_sockets;
static struct reliefos_net_config fixture_config;
static bool fixture_interface_up;
uint32_t net_sequence;
uint16_t net_ipv4_id;
static struct task current;
static uint64_t now = 1000;
static const struct in6_addr loop6 = {.s6_addr = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}};
struct queued { struct net_namespace *ns; struct net_ipv6_path path; uint32_t length; uint8_t data[1500]; };
static struct queued queue[32];
static unsigned head, tail;

static unsigned allocations;
void *kernel_malloc(size_t n)
{
    void *p = calloc(1, n);
    if (p) ++allocations;
    return p;
}
void kernel_free(void *p) { if (p) { assert(allocations); --allocations; free(p); } }
struct task *sched_current_task(void) { return &current; }
uint64_t time_uptime_ms(void) { return now; }
uint64_t time_ticks(void) { return now; }
void sched_sleep_current_until(uint64_t tick) { (void)tick; }
void kernel_wait_queue_init(struct kernel_wait_queue *q) { memset(q, 0, sizeof(*q)); }
int kernel_wait_queue_add(struct kernel_wait_queue *q, struct task *t) { (void)q; (void)t; return 0; }
void kernel_wait_queue_remove(struct kernel_wait_queue *q, struct task *t) { (void)q; (void)t; }
uint32_t kernel_wait_queue_wake_all(struct kernel_wait_queue *q) { (void)q; return 0; }
void kernel_poll_readiness_notify(void) {}
void console_log(enum console_log_level level, const char *format, ...) { (void)level; (void)format; }
int net_get_config(struct reliefos_net_config *out) { *out = net_config; return 0; }
struct reliefos_net_config *net_interface_legacy_config(void) { return &fixture_config; }
bool *net_interface_legacy_up(void) { return &fixture_interface_up; }
bool net_interface_exists(struct net_namespace *ns, uint32_t index)
{ (void)ns; return index == NET_IF_LOOPBACK; }
bool net_interface_is_ready(struct net_namespace *ns, uint32_t index)
{ return net_interface_exists(ns, index) && (!ns || ns->loopback.up); }
uint32_t net_interface_for_ipv4(struct net_namespace *ns, uint32_t ip) { return (ip >> 24) == 127 && (!ns || ns->loopback.config.local_ip) ? 1 : 0; }
uint32_t netdev_next(uint32_t after) { (void)after;return 0; }
int netdev_send(uint32_t index,const void *data,uint32_t length)
{ (void)index;(void)data;(void)length;return -LINUX_ENETDOWN; }
int net_ipv4_route_lookup(struct net_namespace *ns, uint32_t destination,uint32_t source,uint32_t scope,struct net_ipv4_path *out)
{
    if ((destination >> 24) != 127 || (scope && scope != 1) ||
        (source && (source >> 24) != 127)) return -LINUX_ENETUNREACH;
    if (!net_interface_is_ready(ns, 1)) return -LINUX_ENETDOWN;
    *out=(struct net_ipv4_path){.source=source?source:0x7f000001u,.destination=destination,
                                .next_hop=destination,.ifindex=1};
    return 0;
}
int e1000_is_ready(void) { return 0; }
int e1000_send(const void *data, uint32_t length) { (void)data; (void)length; return -LINUX_ENETDOWN; }
int net_resolve_mac(uint32_t ip, uint32_t timeout, uint8_t *out) { (void)ip; (void)timeout; (void)out; return -1; }
int net_resolve_mac_on(struct net_namespace *ns, uint32_t index,uint32_t ip,uint32_t timeout,uint8_t *out)
{ (void)index;return net_resolve_mac(ip,timeout,out); }
uint32_t net_route_arp_ip(uint32_t ip) { return ip; }
uint32_t net_ensure_ipv4_config(uint32_t timeout, int dns) { (void)timeout; (void)dns; return RELIEFOS_NET_STATUS_OK; }
void net_poll_once(struct net_arp_wait *a, struct net_ping_wait *p, struct net_udp_wait *u, struct net_tcp_wait *t)
{ (void)a; (void)p; (void)u; (void)t; }
void net_write_eth(uint8_t *frame, const uint8_t *mac, uint16_t type)
{ (void)frame; (void)mac; (void)type; }
void net_write_eth_on(struct net_namespace *ns, uint32_t index,uint8_t *frame,const uint8_t *mac,uint16_t type)
{ (void)index;net_write_eth(frame,mac,type); }
uint32_t net_ipv6_addresses(struct net_namespace *ns, struct net_ipv6_address *out,uint32_t cap)
{ if (ns && !ns->loopback.config.local_ip) return 0; if (cap) out[0] = (struct net_ipv6_address){.address=loop6,.ifindex=1}; return 1; }
int net_ipv6_route(struct net_namespace *ns, const struct in6_addr *destination,uint32_t scope,
                   const struct in6_addr *bound,struct net_ipv6_path *path)
{
    if (!net_interface_is_ready(ns, 1)) return -LINUX_ENETDOWN;
    static const struct in6_addr zero = {0};
    if (memcmp(destination,&loop6,16) || (scope && scope != 1)) return -LINUX_ENETUNREACH;
    *path = (struct net_ipv6_path){.source=memcmp(bound,&zero,16) ? *bound : loop6,
                                  .destination=*destination,.ifindex=1,.mtu=1280};
    return 0;
}
uint16_t net_ipv6_checksum(const struct in6_addr *source,const struct in6_addr *destination,
                           uint8_t protocol,const void *data,uint32_t length)
{
    uint8_t trailer[8] = {0}; net_put_u32(trailer,length); trailer[7] = protocol;
    uint32_t sum = net_checksum_partial(0,source->s6_addr,16);
    sum = net_checksum_partial(sum,destination->s6_addr,16);
    sum = net_checksum_partial(sum,trailer,8);
    return net_checksum_finish(net_checksum_partial(sum,data,length));
}
int net_ipv6_output(struct net_namespace *ns, const struct net_ipv6_path *path,uint8_t protocol,const void *data,
                    uint32_t length,int hops,uint32_t flowinfo,bool df,bool multicast_loop)
{
    if (!net_interface_is_ready(ns, path->ifindex)) return -LINUX_ENETDOWN;
    (void)hops; (void)flowinfo; (void)df; (void)multicast_loop;
    assert(protocol == 6 && length <= sizeof(queue[0].data));
    assert(!net_ipv6_checksum(&path->source,&path->destination,protocol,data,length));
    assert(tail - head < 32);
    struct queued *q = &queue[tail++ % 32]; q->ns = net_namespace_get(ns); q->path = *path; q->length = length;
    memcpy(q->data,data,length);
    return (int)length;
}
void net_poll_packets(void)
{
    net_tcp_service_sockets();
    while (head < tail) {
        struct queued q = queue[head++ % 32];
        if (net_interface_is_ready(q.ns, q.path.ifindex))
            net_tcp6_input(q.ns, &q.path.source,&q.path.destination,q.data,q.length,q.path.ifindex);
        net_namespace_put(q.ns);
        assert(head <= tail && tail - head < 32);
    }
}

static int open6(void)
{
    struct reliefos_net_socket_open request = {.domain=RELIEFOS_NET_AF_INET,.type=RELIEFOS_NET_SOCK_STREAM};
    assert(!net_socket_open(&request,1,0) && request.status == RELIEFOS_NET_STATUS_OK);
    assert(!net_socket_set_ipv6(request.socket,true));
    net_socket_pin_fd(request.socket);
    return request.socket;
}

/* Old Netty leaves sin6_scope_id unset for unscoped addresses. Linux ignores
 * that field rather than interpreting the leftover bytes as an interface. */
static void test_bind_scope(void)
{
    static const struct in6_addr addresses[] = {
        {0},
        {.s6_addr={0,0,0,0,0,0,0,0,0,0,255,255,0,0,0,0}},
        {.s6_addr={0,0,0,0,0,0,0,0,0,0,255,255,127,0,0,1}},
        {.s6_addr={0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}},
    };
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(addresses[0]); ++i) {
        int listener = open6();
        uint32_t device = 1;
        assert(!net_socket_bound_device(listener,true,&device));
        struct sockaddr_in6 address = {.sin6_family=AF_INET6,
            .sin6_addr=addresses[i],.sin6_scope_id=0xa5a5a5a5u};
        int result = net_socket_bind6_fd(listener,&address);
        printf("TCP unscoped bind case %u: %d\n",i,result);
        fflush(stdout);
        assert(!result);
        struct sockaddr_in6 bound;
        assert(!net_socket_address6(listener,false,&bound) && !bound.sin6_scope_id);
        assert(!net_socket_bound_device(listener,false,&device) && device == 1);
        assert(!net_socket_listen_fd(listener,1));
    }
    int listener = open6();
    struct sockaddr_in6 address = {.sin6_family=AF_INET6,
        .sin6_addr={.s6_addr={0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,1}},
        .sin6_scope_id=0xa5a5a5a5u};
    assert(net_socket_bind6_fd(listener,&address) == -LINUX_ENODEV);
    address.sin6_scope_id=0;
    assert(net_socket_bind6_fd(listener,&address) == -LINUX_EINVAL);
    address.sin6_addr=loop6;
    assert(!net_socket_bind6_fd(listener,&address));
}

/* Exercise real release and GC, including endpoint-owned namespace references. */
static void cleanup_tcp(void)
{
    net_poll_packets();
    for (struct net_socket *s = net_sockets; s;) {
        struct net_socket *next = s->registry_next;
        net_socket_mark_closed(s, RELIEFOS_NET_STATUS_SOCKET_CLOSED);
        net_socket_release_fd(s->handle);
        s = next;
    }
    now += NET_SOCKET_CLOSE_HOLD_MS + 1;
    struct reliefos_net_connection_list snapshot = {0};
    assert(!net_connections(&snapshot, &current));
    assert(!net_sockets);
}

static void assert_tcp6_proc(struct net_namespace *ns, int present, int absent)
{
    current.net_ns = ns;
    char text[4096] = {0}, identity[64];
    struct text_stream stream = {.buffer = text, .capacity = sizeof(text) - 1};
    assert(!net_proc_emit(&stream, "tcp6"));
    snprintf(identity, sizeof(identity), " %llu\n",
             (unsigned long long)((2ULL << 60) | (uint32_t)present));
    assert(strstr(text, identity));
    snprintf(identity, sizeof(identity), " %llu\n",
             (unsigned long long)((2ULL << 60) | (uint32_t)absent));
    assert(!strstr(text, identity));
}

/* Losing scope in native input, mapped dispatch or accept inheritance makes
 * identical tuples collide or deliver a payload to the other namespace. */
static void test_tcp6_creating_network(bool mapped)
{
    struct net_namespace *spaces[2];
    int listeners[2], clients[2], children[2];
    struct sockaddr_in6 server = {.sin6_family = AF_INET6,
        .sin6_port = __builtin_bswap16(55200), .sin6_addr = loop6};
    if (mapped) server.sin6_addr = (struct in6_addr){
        .s6_addr = {0,0,0,0,0,0,0,0,0,0,255,255,127,0,0,1}};
    struct sockaddr_in6 local = server;
    local.sin6_port = __builtin_bswap16(55201);
    for (unsigned i = 0; i < 2; ++i) {
        assert(!net_namespace_create(NULL, &spaces[i]));
        current.net_ns = spaces[i];
        int down = open6();
        unsigned queued_before = tail - head;
        assert(net_socket_connect6_fd(down, &server, true) == -LINUX_ENETDOWN);
        assert(tail - head == queued_before && !net_tcp_loop_pending());
        net_socket_release_fd(down);
        assert(spaces[i]->references == 1);
        spaces[i]->loopback.up = true;
        spaces[i]->loopback.config.local_ip = 0x7f000001;
        spaces[i]->loopback.config.subnet_mask = 0xff000000;
        current.net_ns = spaces[i];
        listeners[i] = open6();
        clients[i] = open6();
        assert(!net_socket_bind6_fd(listeners[i], &server));
        assert(!net_socket_listen_fd(listeners[i], 2));
        assert(!net_socket_bind6_fd(clients[i], &local));
        uint32_t physical = 2;
        assert(!net_socket_bound_device(clients[i], true, &physical));
        physical = 0;
        assert(!net_socket_bound_device(clients[i], true, &physical));
    }
    current.net_ns = NULL;
    for (unsigned i = 0; i < 2; ++i)
        assert(net_socket_connect6_fd(clients[i], &server, true) == -LINUX_EINPROGRESS);
    net_poll_packets();
    for (unsigned i = 0; i < 2; ++i) {
        children[i] = net_socket_accept_peek(listeners[i]);
        assert(children[i] > 0 && !net_socket_accept_commit(listeners[i], children[i]));
        assert(net_socket_namespace(children[i]) == spaces[i]);
        assert(spaces[i]->references == 4);
    }
    for (unsigned i = 0; i < 2; ++i) {
        current.net_ns = spaces[1 - i];
        char payload = (char)('A' + i), data = 0;
        struct reliefos_net_socket_io io = {.socket = clients[i], .buffer = &payload, .length = 1};
        assert(!net_socket_send(&io, 0) && io.transferred == 1);
        net_poll_packets();
        assert(net_socket_available(children[1 - i]) == 0);
        io = (struct reliefos_net_socket_io){.socket = children[i], .buffer = &data, .length = 1};
        assert(!net_socket_recv(&io, 0) && io.transferred == 1 && data == payload);
        net_poll_packets();
        assert_tcp6_proc(spaces[i], children[i], children[1 - i]);
    }
    if (!mapped) {
        uint8_t quote[48] = {0x60};
        net_put_u16(quote + 4, 20);
        quote[6] = IPV4_PROTO_TCP;
        memcpy(quote + 8, &loop6, 16);
        memcpy(quote + 24, &loop6, 16);
        net_put_u16(quote + 40, 55201);
        net_put_u16(quote + 42, 55200);
        net_ipv6_socket_error_on(NULL, 1, quote, sizeof(quote), LINUX_EHOSTUNREACH, 0);
        assert(!net_socket_error(clients[0], false) && !net_socket_error(clients[1], false));
        net_ipv6_socket_error_on(spaces[0], 1, quote, sizeof(quote), LINUX_EHOSTUNREACH, 0);
        assert(net_socket_error(clients[0], true) == LINUX_EHOSTUNREACH);
        assert(!net_socket_error(clients[1], false));
        net_ipv6_socket_error_on(spaces[1], 1, quote, sizeof(quote), LINUX_EMSGSIZE, 1280);
        assert(!net_socket_error(clients[0], false) && !net_socket_error(clients[1], false));
    }
    current.net_ns = NULL;
    cleanup_tcp();
    for (unsigned i = 0; i < 2; ++i) {
        assert(spaces[i]->references == 1);
        net_namespace_put(spaces[i]);
    }
    assert(!allocations);
    printf("PASS TCP %s creating-net same tuple, deferred handshake, accept, data, proc and error isolation\n",
           mapped ? "mapped" : "native IPv6");
}

static void test_tcp6_owner_capability(bool mapped)
{
    struct task saved = current;
    struct user_namespace *owner, *sibling;
    assert(!user_namespace_create(&current, &owner));
    assert(!user_namespace_create(&current, &sibling));
    struct net_namespace *ns;
    assert(!net_namespace_create(owner, &ns));
    ns->loopback.up = true;
    ns->loopback.config.local_ip = 0x7f000001;
    ns->loopback.config.subnet_mask = 0xff000000;
    current.net_ns = ns;
    current.user_ns = owner;
    current.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    int allowed = open6(), denied = open6();
    current.net_ns = NULL;
    int initial = open6();
    struct sockaddr_in6 address = {.sin6_family = AF_INET6,
        .sin6_port = __builtin_bswap16(100), .sin6_addr = loop6};
    if (mapped) address.sin6_addr = (struct in6_addr){
        .s6_addr = {0,0,0,0,0,0,0,0,0,0,255,255,127,0,0,1}};
    assert(!net_socket_bind6_fd(allowed, &address));
    assert(net_socket_bind6_fd(initial, &address) == -LINUX_EACCES);
    address.sin6_port = __builtin_bswap16(101);
    current.user_ns = sibling;
    assert(net_socket_bind6_fd(denied, &address) == -LINUX_EACCES);
    current.user_ns = owner;
    current.cap_effective = 0;
    assert(net_socket_bind6_fd(denied, &address) == -LINUX_EACCES);
    cleanup_tcp();
    assert(ns->references == 1);
    net_namespace_put(ns);
    assert(owner->references == 1 && sibling->references == 1);
    current = saved;
    user_namespace_put(owner);
    user_namespace_put(sibling);
    assert(!allocations);
    printf("PASS TCP %s owner CAP_NET_BIND_SERVICE after task movement\n", mapped ? "mapped" : "native IPv6");
}

int main(void)
{
    current.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    test_bind_scope();
    int listener = open6(), client = open6();
    struct sockaddr_in6 addr = {.sin6_family=AF_INET6,.sin6_port=__builtin_bswap16(55010),.sin6_addr=loop6};
    struct sockaddr_in6 bind_address = addr;
    bind_address.sin6_scope_id = 0xa5a5a5a5u;
    assert(!net_socket_bind6_fd(listener,&bind_address));
    assert(!net_socket_listen_fd(listener,4));
    assert(net_socket_connect6_fd(client,&addr,true) == -LINUX_EINPROGRESS);
    net_poll_packets();
    /* A peer may send and half-close before its listener calls accept. */
    struct reliefos_net_socket_io io = {.socket=client,.buffer="hello",.length=5};
    assert(!net_socket_send(&io,0) && io.transferred == 5);
    net_poll_packets();
    assert(!net_socket_shutdown_fd(client,SHUT_WR));
    net_poll_packets();
    assert(net_socket_poll_fd(listener,0,POLLIN) & POLLIN);
    int child = net_socket_accept_peek(listener);
    assert(child > 0 && !net_socket_accept_commit(listener,child));
    struct sockaddr_in6 peer;
    assert(!net_socket_address6(child,true,&peer) && peer.sin6_family == AF_INET6 && !memcmp(&peer.sin6_addr,&loop6,16));
    char bytes[8] = {0}; io = (struct reliefos_net_socket_io){.socket=child,.buffer=bytes,.length=sizeof(bytes)};
    assert(!net_socket_recv(&io,0) && io.transferred == 5 && !memcmp(bytes,"hello",5));
    assert(net_socket_poll_fd(child,0,POLLIN) & POLLIN);
    int dual = open6(), mapped_client = open6();
    struct sockaddr_in6 any = {.sin6_family=AF_INET6,.sin6_port=__builtin_bswap16(55011),
        .sin6_scope_id=0xa5a5a5a5u};
    assert(!net_socket_bind6_fd(dual,&any) && !net_socket_listen_fd(dual,4));
    struct sockaddr_in6 mapped = {.sin6_family=AF_INET6,.sin6_port=any.sin6_port,
        .sin6_addr={.s6_addr={0,0,0,0,0,0,0,0,0,0,255,255,127,0,0,1}}};
    assert(net_socket_connect6_fd(mapped_client,&mapped,true) == -LINUX_EINPROGRESS);
    net_poll_packets();
    int mapped_child = net_socket_accept_peek(dual);
    assert(mapped_child > 0 && !net_socket_accept_commit(dual,mapped_child));
    assert(!net_socket_address6(mapped_child,true,&peer));
    assert(peer.sin6_addr.s6_addr[10] == 255 && peer.sin6_addr.s6_addr[11] == 255 && peer.sin6_addr.s6_addr[12] == 127);
    io = (struct reliefos_net_socket_io){.socket=mapped_client,.buffer="mapped",.length=6};
    assert(!net_socket_send(&io,0) && io.transferred == 6);
    net_poll_packets();
    io = (struct reliefos_net_socket_io){.socket=mapped_child,.buffer=bytes,.length=sizeof(bytes)};
    assert(!net_socket_recv(&io,0) && io.transferred == 6 && !memcmp(bytes,"mapped",6));
    int only = open6();
    int only_value = 1;
    assert(!net_socket_ipv6_option(only,true,IPV6_V6ONLY,&only_value));
    any.sin6_port = __builtin_bswap16(55012);
    assert(!net_socket_bind6_fd(only,&any) && !net_socket_listen_fd(only,4));
    struct reliefos_net_socket_open v4request = {.domain=RELIEFOS_NET_AF_INET,.type=RELIEFOS_NET_SOCK_STREAM};
    assert(!net_socket_open(&v4request,1,0) && v4request.status == RELIEFOS_NET_STATUS_OK);
    net_socket_pin_fd(v4request.socket);
    assert(net_socket_connect_fd(v4request.socket,0x7f000001,55012,true) == -LINUX_EINPROGRESS);
    net_poll_packets();
    assert(net_socket_error(v4request.socket,true) == LINUX_ECONNREFUSED);
    cleanup_tcp();
    test_tcp6_creating_network(false);
    test_tcp6_creating_network(true);
    test_tcp6_owner_capability(false);
    test_tcp6_owner_capability(true);
    assert(!allocations);
    puts("PASS IPv6 and IPv4-mapped TCP deferred loopback handshake, accept, payload and FIN");
}

bool net_interface_is_up(struct net_namespace *ns, uint32_t index) { return net_interface_is_ready(ns, index); }

/* Unrelated proc providers stay at the boundary of this TCP-only fixture. */
uint32_t net_ipv6_routes(struct net_namespace *ns, struct net_ipv6_route *out, uint32_t cap)
{ (void)ns; (void)out; (void)cap; return 0; }
uint32_t net_ipv4_routes(struct net_namespace *ns, struct net_ipv4_route *out, uint32_t cap)
{ (void)ns; (void)out; (void)cap; return 0; }
uint32_t net_interface_next(struct net_namespace *ns, uint32_t after)
{ (void)ns; return after < 1 ? 1 : 0; }
bool net_interface_name(struct net_namespace *ns, uint32_t index, char out[16])
{ if (!net_interface_exists(ns, index)) return false; strcpy(out, "lo"); return true; }
void net_udp_proc_emit(struct net_namespace *ns, struct text_stream *s) { (void)ns; (void)s; abort(); }
void net_udp6_proc_emit(struct net_namespace *ns, struct text_stream *s) { (void)ns; (void)s; abort(); }
void net_loopback_proc_emit(struct net_namespace *ns, struct text_stream *s) { (void)ns; (void)s; abort(); }
void net_device_counters(struct net_proc_counters *out) { (void)out; abort(); }
void net_arp_proc_emit(struct net_namespace *ns, struct text_stream *s) { (void)ns; (void)s; abort(); }
void unix_proc_emit(struct text_stream *s) { (void)s; abort(); }
void net_udp6_error_on(struct net_namespace *ns, uint32_t index,
                       const struct in6_addr *src, const struct in6_addr *dst,
                       uint16_t sport, uint16_t dport, int error, uint32_t mtu)
{ (void)ns; (void)index; (void)src; (void)dst; (void)sport; (void)dport; (void)error; (void)mtu; abort(); }
void net_udp_error_input(struct net_namespace *ns, uint32_t index,
    const uint8_t *packet, uint32_t length, const struct sock_extended_err *error,
    const struct sockaddr_storage *offender)
{ (void)ns; (void)index; (void)packet; (void)length; (void)error; (void)offender; abort(); }

void netdev_counters(uint32_t index, struct net_proc_counters *out)
{ (void)index; *out = (struct net_proc_counters){0}; }

struct net_interface *net_interface_get(struct net_namespace *ns, uint32_t index)
{
    static struct net_interface ethernet = {.index = 2, .up = true};
    return !ns && index >= 2 ? &ethernet : NULL;
}
uint32_t net_interface_mtu(const struct net_interface *iface)
{ assert(iface); return 1500; }

const uint8_t *net_interface_mac(struct net_namespace *ns, uint32_t index)
{ assert(!ns); return netdev_mac(index); }
int net_interface_transmit(struct net_namespace *ns, uint32_t index, const void *data, uint32_t length)
{ assert(!ns); return netdev_send(index, data, length); }

void net_interface_counters(struct net_namespace *ns, uint32_t index, struct net_proc_counters *out)
{ (void)ns; netdev_counters(index, out); }

const uint8_t *netdev_mac(uint32_t index)
{ (void)index; static const uint8_t mac[6]; return mac; }
