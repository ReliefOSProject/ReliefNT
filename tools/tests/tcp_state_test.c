#include <reliefnt/console.h>
#include <linux/in.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <reliefnt/net_namespace.h>
#include "modules/network.h"
#include "../../kernel/syscall/ipc/socket.c"
#include "../../net/proc.c"

/* Native IPv6 routing is enabled only for focused transport fixtures. */
static bool ipv6_passive_options;
static uint8_t ipv6_sent_segment[NET_FRAME_MAX];
static uint32_t ipv6_sent_segment_length;
/* IPv4-only legacy state fixture: native IPv6 transport has its own link model. */
__attribute__((weak)) uint32_t net_ipv6_addresses(struct net_namespace *ns, struct net_ipv6_address *out,uint32_t cap)
{ (void)ns; (void)out; (void)cap; return 0; }
__attribute__((weak)) uint32_t net_ipv6_routes(struct net_namespace *ns, struct net_ipv6_route *out,uint32_t cap)
{ (void)ns; (void)out; (void)cap; return 0; }
__attribute__((weak)) int net_ipv6_route(struct net_namespace *ns, const struct in6_addr *dst,uint32_t scope,
                                         const struct in6_addr *bound,struct net_ipv6_path *path)
{
    (void)ns; (void)scope;
    if (!ipv6_passive_options) return -LINUX_ENETUNREACH;
    *path = (struct net_ipv6_path){.source = *bound, .destination = *dst, .ifindex = 2, .mtu = 1280};
    return 0;
}
__attribute__((weak)) uint16_t net_ipv6_checksum(const struct in6_addr *src,const struct in6_addr *dst,
                                                  uint8_t protocol,const void *data,uint32_t length)
{ (void)src; (void)dst; (void)protocol; (void)data; (void)length; return 0; }
__attribute__((weak)) int net_ipv6_output(struct net_namespace *ns, const struct net_ipv6_path *path,uint8_t protocol,const void *data,
                                           uint32_t length,int hops,uint32_t flowinfo,bool df,bool loop)
{
    (void)ns; (void)path; (void)hops; (void)flowinfo; (void)df; (void)loop;
    if (protocol == 6 && length <= sizeof(ipv6_sent_segment)) {
        memcpy(ipv6_sent_segment, data, length);
        ipv6_sent_segment_length = length;
    }
    return ipv6_passive_options ? 0 : -LINUX_ENETUNREACH;
}
__attribute__((weak)) bool net_ipv6_maintenance_pending(void) { return false; }
__attribute__((weak)) bool net_ipv6_poll(void) { return false; }
__attribute__((weak)) void net_ipv6_input(const uint8_t *frame,uint32_t length) { (void)frame; (void)length; }
__attribute__((weak)) void net_ipv6_transport_proc_emit(struct text_stream *stream,const char *leaf)
{ (void)stream; (void)leaf; }
__attribute__((weak)) void net_ipv6_transport_proc_emit_on(struct net_namespace *ns, struct text_stream *stream,const char *leaf)
{ (void)ns; (void)stream; (void)leaf; }
__attribute__((weak)) int task_netlink_send(struct task_file *file,const void *data,uint32_t length,
                                            uint32_t flags,uint64_t address,uint32_t size)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)size; return -LINUX_EBADF; }
__attribute__((weak)) int task_netlink_recv(struct task_file *file,void *data,uint32_t length,
                                            uint32_t flags,uint64_t address,uint64_t size)
{ (void)file; (void)data; (void)length; (void)flags; (void)address; (void)size; return -LINUX_EBADF; }

static uint64_t now_ms;
static uint8_t sent_frame[2048];
static uint8_t sent_frames[128][2048];
static uint32_t sent_lengths[128];
static uint32_t sent_length;
static uint32_t sent_count;
static int send_error;
static bool arp_reply_pending;
static bool fixture_nic_ready = true;
static int allocation_failure;
static int allocation_fail_after = -1;
static int buffers;
static bool advance_poll_clock;
static struct task current_task;
static unsigned wait_queue_adds;
static unsigned wait_queue_removes;
static unsigned wait_queue_wakes;
static unsigned sleep_deadlines;
static unsigned network_poll_count;
void *kernel_malloc(size_t size)
{
    if (allocation_fail_after == 0) return NULL;
    if (allocation_fail_after > 0) --allocation_fail_after;
    void *p = allocation_failure ? NULL : malloc(size);
    if (p) ++buffers;
    return p;
}
void kernel_free(void *p) { if (p) { --buffers; free(p); } }
uint64_t time_uptime_ms(void) { return now_ms; }
int e1000_is_ready(void) { return fixture_nic_ready; }
const uint8_t *e1000_mac(void) { static const uint8_t mac[6] = {2, 3, 4, 5, 6, 7}; return mac; }
void e1000_get_info(struct e1000_info *info) { *info = (struct e1000_info){.present=1, .active=1}; }
int e1000_send(const void *data, uint32_t length)
{
    assert(length <= sizeof(sent_frame));
    __builtin_memcpy(sent_frame, data, length);
    sent_length = length;
    uint32_t index = sent_count % 128u;
    __builtin_memcpy(sent_frames[index], data, length);
    sent_lengths[index] = length;
    ++sent_count;
    if (!send_error && length >= 42 && net_get_u16(sent_frame + 12) == ETH_TYPE_ARP &&
        net_get_u16(sent_frame + 20) == ARP_OPER_REQUEST) arp_reply_pending = true;
    return send_error;
}
int e1000_poll(void *frame, uint32_t capacity, uint32_t *length)
{
    ++network_poll_count;
    *length = 0;
    if (advance_poll_clock) ++now_ms;
    if (!arp_reply_pending) return 0;
    assert(capacity >= 42);
    arp_reply_pending = false;
    uint8_t *reply = frame;
    const uint8_t peer[6] = {2,9,8,7,6,5};
    net_memcpy(reply, sent_frame, 42);
    net_memcpy(reply, e1000_mac(), 6);
    net_memcpy(reply + 6, peer, 6);
    net_put_u16(reply + 20, ARP_OPER_REPLY);
    net_memcpy(reply + 22, peer, 6);
    net_put_u32(reply + 28, net_get_u32(sent_frame + 38));
    net_memcpy(reply + 32, e1000_mac(), 6);
    net_put_u32(reply + 38, net_get_u32(sent_frame + 28));
    *length = 42;
    return 1;
}
void net_udp_input_ex(struct net_namespace *ns, uint32_t source, uint32_t destination, uint16_t source_port,
                       uint16_t destination_port, const void *data, uint32_t length, int ifindex, uint8_t ttl)
{ (void)ns; (void)ifindex; (void)source; (void)destination; (void)source_port; (void)destination_port; (void)data; (void)length; (void)ttl; }
void net_packet_input(const void *frame, uint32_t length) { (void)frame; (void)length; }
void console_printf(const char *format, ...) { (void)format; }

void console_log(enum console_log_level level, const char *format, ...)
{
    (void)level; (void)format;
}
bool user_range_ok(uint64_t address, uint64_t length)
{ return address != 0 && length != 0; }
bool user_range_writable(uint64_t address, uint64_t length)
{ return user_range_ok(address, length); }

struct task *sched_current_task(void) { return &current_task; }
uint64_t time_ticks(void) { return now_ms * RELIEFNT_TICK_HZ / 1000u; }
void sched_sleep_current_until(uint64_t tick) { (void)tick; ++sleep_deadlines; }
void sched_block_current(void) { assert(!"unexpected infinite wait in timeout test"); }
int kernel_wait_queue_add(struct kernel_wait_queue *queue, struct task *task)
{ (void)queue; assert(task == &current_task); ++wait_queue_adds; return 0; }
void kernel_wait_queue_remove(struct kernel_wait_queue *queue, struct task *task)
{ (void)queue; (void)task; ++wait_queue_removes; }
uint32_t kernel_wait_queue_wake_all(struct kernel_wait_queue *queue)
{ (void)queue; ++wait_queue_wakes; return 0; }
void kernel_wait_queue_init(struct kernel_wait_queue *queue)
{ __builtin_memset(queue, 0, sizeof(*queue)); }
void kernel_poll_readiness_notify(void) { }
/** @brief Discard sysfs events outside this TCP-only fixture's receive model. */
__attribute__((weak)) void netlink_uevent_network(struct net_namespace *ns, const char *action,
    const char *devpath, const char *subsystem, const char *properties, uint32_t length)
{ (void)ns; (void)action; (void)devpath; (void)subsystem; (void)properties; (void)length; }
int task_packet_send(struct task_file *file, const void *buffer, uint32_t length,
                     uint32_t flags, uint64_t address, uint32_t address_length)
{ (void)file; (void)buffer; (void)length; (void)flags; (void)address; (void)address_length; return -LINUX_EOPNOTSUPP; }
int task_udp_send(struct task_file *file, const void *buffer, uint32_t length,
                  uint32_t flags, uint64_t address, uint32_t address_length)
{ (void)file; (void)buffer; (void)length; (void)flags; (void)address; (void)address_length; return -LINUX_EOPNOTSUPP; }
int task_packet_recv(struct task_file *file, void *buffer, uint32_t length,
                     uint32_t flags, uint64_t address, uint64_t address_length)
{ (void)file; (void)buffer; (void)length; (void)flags; (void)address; (void)address_length; return -LINUX_EOPNOTSUPP; }
int task_udp_recv(struct task_file *file, void *buffer, uint32_t length,
                  uint32_t flags, uint64_t address, uint64_t address_length)
{ (void)file; (void)buffer; (void)length; (void)flags; (void)address; (void)address_length; return -LINUX_EOPNOTSUPP; }

/* UDP and NIC counters are separate owners; this fixture only supplies their
 * boundaries. TCP, route, ARP and UNIX emitters execute production bodies. */
void net_udp_proc_emit(struct net_namespace *ns, struct text_stream *stream)
{
    (void)ns;
    (void)stream;
    abort();
}
void net_udp6_proc_emit(struct net_namespace *ns, struct text_stream *stream)
{ (void)ns; (void)stream; abort(); }
void net_loopback_proc_emit(struct net_namespace *ns, struct text_stream *stream)
{
    (void)ns;
    (void)stream;
    abort();
}
void net_device_counters(struct net_proc_counters *out)
{
    (void)out;
    abort();
}

static void test_proc_network(struct net_socket *socket)
{
    char text[4096] = {0}, identity[64];
    struct text_stream stream = {.buffer = text, .capacity = sizeof(text) - 1};
    assert(!net_proc_emit(&stream, "tcp"));
    snprintf(identity, sizeof(identity), " 1000 0 %llu\n",
             (unsigned long long)((2ULL << 60) | (uint32_t)socket->handle));
    assert(strstr(text, "0f00250a:c738 0200250a:1f40 01"));
    assert(strstr(text, "00000000:00000002") && strstr(text, identity));
    assert(net_proc_emit(&stream, "absent") == -LINUX_ENOENT);
    struct reliefos_net_config saved = net_config;
    bool was_up = net_interface_up;
    net_config.local_ip = 0x0a25000f;
    net_config.subnet_mask = 0xffffff00;
    net_config.gateway_ip = 0x0a250002;
    net_interface_up = true;
    memset(text, 0, sizeof(text));
    stream = (struct text_stream){.buffer = text, .capacity = sizeof(text) - 1};
    assert(!net_proc_emit(&stream, "route"));
    assert(strstr(text, "eth0\t0000250a\t00000000\t0001") && strstr(text, "00ffffff"));
    assert(strstr(text, "eth0\t00000000\t0200250a\t0003"));
    const uint8_t mac[] = {2, 3, 4, 5, 6, 7};
    net_arp_store_on(NULL, 2, 0x0a250002, mac);
    memset(text, 0, sizeof(text));
    stream = (struct text_stream){.buffer = text, .capacity = sizeof(text) - 1};
    assert(!net_proc_emit(&stream, "arp") && strstr(text, "10.37.0.2"));
    assert(strstr(text, "02:03:04:05:06:07") && strstr(text, "eth0"));
    net_config = saved;
    net_interface_up = was_up;
    net_arp_cache_clear();
}

static void test_tcp_peek(struct net_socket *s)
{
    uint32_t saved_head=s->rx_head,saved_length=s->rx_len;
    bool saved_fin=s->fin_received;
    s->rx_head=NET_SOCKET_RX_CAP-3;s->rx_len=8;s->fin_received=false;
    const unsigned char text[]="HTTP/1.0";
    for(unsigned n=0;n<8;++n)s->rx[(s->rx_head+n)%NET_SOCKET_RX_CAP]=text[n];
    struct task_file file={.flags=TASK_FILE_FLAG_SOCKET_INET,.aux=s->handle};
    unsigned before=wait_queue_adds,sent_before=sent_count;
    unsigned char data[16]={0};
    for(unsigned repeat=0;repeat<2;++repeat) {
        assert(task_inet_recv(&file,data,8,MSG_PEEK|MSG_DONTWAIT)==8);
        assert(!__builtin_memcmp(data,text,8) && s->rx_head==NET_SOCKET_RX_CAP-3 && s->rx_len==8);
        assert(sent_count==sent_before && !(file.flags&RELIEFOS_O_NONBLOCK));
    }
    assert(task_inet_recv(&file,data,8,MSG_TRUNC)==-LINUX_EOPNOTSUPP && s->rx_len==8);
    assert(task_inet_read(&file,data,8)==8 && !__builtin_memcmp(data,text,8) && !s->rx_len);
    assert(task_inet_recv(&file,data,8,MSG_PEEK|MSG_DONTWAIT)==-RELIEFOS_EAGAIN);
    assert(wait_queue_adds==before && !(file.flags&RELIEFOS_O_NONBLOCK));
    s->fin_received=true;
    assert(task_inet_recv(&file,data,8,MSG_PEEK|MSG_DONTWAIT)==0);
    assert(task_inet_recv(&file,NULL,0,MSG_PEEK)==0);
    s->rx_head=saved_head;s->rx_len=saved_length;s->fin_received=saved_fin;
}

static void test_small_reads(struct net_socket *s)
{
    s->remote_seq += NET_SOCKET_RX_CAP - s->rx_len;
    s->rx_len = NET_SOCKET_RX_CAP;
    for (unsigned i = 0; i < NET_SOCKET_RX_CAP; ++i) s->rx[i] = i % 251;
    assert(net_send_tcp_to_mac(s->dst_mac, s->local_ip, s->remote_ip,
        s->local_port, s->remote_port, s->local_seq, s->remote_seq, TCP_FLAG_ACK, 0, 0) == 0);
    assert(net_get_u16(sent_frame + 48) == 0);
    uint8_t data[NET_SOCKET_RX_CAP];
    struct reliefos_net_socket_io request = {.socket=s->handle, .buffer=data, .length=5};
    unsigned before = sent_count;
    assert(net_socket_recv(&request, 0) == 0 && request.transferred == 5);
    assert(sent_count == before); /* A TLS header must not reopen a five-byte window. */
    for (unsigned i = 0; i < 5; ++i) assert(data[i] == i);
    request.length = NET_TCP_MSS - 5;
    assert(net_socket_recv(&request, 0) == 0 && request.transferred == NET_TCP_MSS - 5);
    assert(sent_count == before + 1 && net_get_u16(sent_frame + 48) >= NET_TCP_MSS);
    for (unsigned i = 0; i < request.transferred; ++i) assert(data[i] == (i + 5) % 251);
    request.length = NET_SOCKET_RX_CAP;
    assert(net_socket_recv(&request, 0) == 0 && request.transferred == NET_SOCKET_RX_CAP - NET_TCP_MSS);
    for (unsigned i = 0; i < request.transferred; ++i) assert(data[i] == (i + NET_TCP_MSS) % 251);
    /* Fill and drain across the end of the receive storage. */
    uint8_t incoming[NET_TCP_MSS];
    for (unsigned i = 0; i < sizeof(incoming); ++i) incoming[i] = i % 251;
    for (unsigned round = 0; round < 100; ++round) {
        net_socket_handle_tcp(s,
            s->remote_seq, s->local_seq, 65535, TCP_FLAG_ACK, incoming, sizeof(incoming));
        request.length = 17;
        assert(net_socket_recv(&request, 0) == 0 && request.transferred == 17);
        assert(!__builtin_memcmp(data, incoming, 17));
        request.length = sizeof(data);
        assert(net_socket_recv(&request, 0) == 0 && request.transferred == sizeof(incoming) - 17);
        assert(!__builtin_memcmp(data, incoming + 17, sizeof(incoming) - 17));
    }
}

static void test_window_edges(struct net_socket *s)
{
    s->remote_seq = 0xfffffff0u;
    s->rx_window_valid = false;
    assert(!s->rx_len);
    assert(net_send_tcp_to_mac(s->dst_mac, s->local_ip, s->remote_ip,
        s->local_port, s->remote_port, s->local_seq, s->remote_seq, TCP_FLAG_ACK, 0, 0) == 0);
    uint32_t end = net_get_u32(sent_frame + 42) + net_get_u16(sent_frame + 48);
    uint8_t input[20] = {0};
    net_socket_handle_tcp(s,
        s->remote_seq, s->local_seq, 65535, TCP_FLAG_ACK, input, sizeof(input));
    assert(s->remote_seq == 4);
    uint32_t next_end = net_get_u32(sent_frame + 42) + net_get_u16(sent_frame + 48);
    assert((int32_t)(next_end - end) >= 0);
    assert(net_get_u16(sent_frame + 48) <= NET_SOCKET_RX_CAP - s->rx_len);
    s->remote_seq += NET_SOCKET_RX_CAP - s->rx_len;
    s->rx_len = NET_SOCKET_RX_CAP;
    assert(net_send_tcp_to_mac(s->dst_mac, s->local_ip, s->remote_ip,
        s->local_port, s->remote_port, s->local_seq, s->remote_seq, TCP_FLAG_ACK, 0, 0) == 0);
    assert(net_get_u16(sent_frame + 48) == 0);
    uint8_t data[NET_TCP_MSS];
    struct reliefos_net_socket_io request = {.socket=s->handle, .buffer=data, .length=sizeof(data)};
    send_error = -1;
    assert(net_socket_recv(&request, 0) == 0 && request.transferred == sizeof(data));
    assert(net_socket_receive_window(s) == 0); /* Failed TX must not publish state. */
    send_error = 0;
    assert(net_socket_recv(&request, 0) == 0 && request.transferred == sizeof(data));
    assert(net_get_u16(sent_frame + 48) == 2 * sizeof(data));
}

static void test_nonblocking_tcp_send_without_ack(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 7, 1000, true);
    struct task_file file = {0};
    uint8_t payload[NET_SOCKET_TX_CAP + 1u];
    unsigned sent_before;
    assert(socket);
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51001;
    socket->remote_port = 8000;
    socket->local_seq = 9000;
    socket->acked_seq = socket->local_seq;
    socket->remote_seq = 12000;
    socket->peer_window = 65535;
    socket->peer_window_valid = true;
    socket->tx_cwnd = 3u * NET_TCP_MSS;
    file.flags = TASK_FILE_FLAG_SOCKET_INET | RELIEFOS_O_NONBLOCK;
    file.aux = (uint32_t)socket->handle;
    for (unsigned i = 0; i < sizeof(payload); ++i) payload[i] = (uint8_t)(i % 251u);

    advance_poll_clock = false;
    sent_before = sent_count;
    int written = task_inet_write(&file, payload, sizeof(payload));
    assert(written > 0 && (uint32_t)written < sizeof(payload));
    assert(written == NET_SOCKET_TX_CAP);
    assert(sent_count == sent_before + 3);
    for (unsigned i = 0; i < 3; ++i) {
        uint8_t *frame = sent_frames[(sent_before + i) % 128u];
        assert(sent_lengths[(sent_before + i) % 128u] == 14u + 20u + 20u + NET_TCP_MSS);
        assert(net_get_u32(frame + 38) == 9000u + i * NET_TCP_MSS);
        assert(!__builtin_memcmp(frame + 54, payload + i * NET_TCP_MSS, NET_TCP_MSS));
    }
    assert(socket->tx_sent == 3u * NET_TCP_MSS);

    assert(task_inet_write(&file, payload, 1) == -LINUX_EAGAIN);
    uint32_t first_seq = 9000;
    now_ms += NET_TCP_INITIAL_RTO_MS;
    net_poll_packets();
    assert(sent_count == sent_before + 4);
    assert(net_get_u32(sent_frame + 38) == first_seq);
    assert(net_get_u16(sent_frame + 16) - 40u == NET_TCP_MSS);
    assert(!__builtin_memcmp(sent_frame + 54, payload, NET_TCP_MSS));

    uint16_t partial_ack = 100;
    net_socket_handle_tcp(socket, socket->remote_seq,
                          first_seq + partial_ack, 65535, TCP_FLAG_ACK, NULL, 0);
    assert(socket->acked_seq == first_seq + partial_ack);
    assert(socket->tx_sent == 3u * NET_TCP_MSS - partial_ack);
    assert(socket->tx_len == NET_SOCKET_TX_CAP - partial_ack);
    net_poll_packets();
    assert(sent_count == sent_before + 4);

    now_ms += NET_TCP_INITIAL_RTO_MS;
    net_poll_packets();
    assert(sent_count == sent_before + 5);
    assert(net_get_u32(sent_frame + 38) == first_seq + partial_ack);
    assert(net_get_u16(sent_frame + 16) - 40u == NET_TCP_MSS);
    assert(!__builtin_memcmp(sent_frame + 54, payload + partial_ack,
                             NET_TCP_MSS));
    now_ms += NET_TCP_INITIAL_RTO_MS * 2u - 1u;
    net_poll_packets();
    assert(sent_count == sent_before + 5);
    ++now_ms;
    net_poll_packets();
    assert(sent_count == sent_before + 6);
    assert(net_get_u32(sent_frame + 38) == first_seq + partial_ack);
    assert(net_get_u16(sent_frame + 16) - 40u == NET_TCP_MSS);

    net_socket_handle_tcp(socket, socket->remote_seq,
                          socket->local_seq, 65535, TCP_FLAG_ACK, NULL, 0);
    net_poll_packets();
    assert(socket->tx_sent == 2u * NET_TCP_MSS);
    uint32_t queue_room = NET_SOCKET_TX_CAP - socket->tx_len;
    assert(task_inet_write(&file, payload, NET_SOCKET_TX_CAP) == (int)queue_room);
    assert(socket->tx_len == NET_SOCKET_TX_CAP);
    file.flags &= ~RELIEFOS_O_NONBLOCK;
    assert(!(net_socket_poll_fd(socket->handle, 0, POLLOUT) & POLLOUT));
    unsigned adds_before = wait_queue_adds;
    unsigned sleeps_before = sleep_deadlines;
    assert(task_inet_write(&file, payload, 1) == KERNEL_SYSCALL_BLOCKED);
    assert(wait_queue_adds == adds_before + 1 && sleep_deadlines == sleeps_before + 1);
    uint32_t ack = socket->acked_seq + 1u;
    unsigned wakes_before = wait_queue_wakes;
    net_socket_handle_tcp(socket, socket->remote_seq,
                          ack, 65535, TCP_FLAG_ACK, NULL, 0);
    assert(wait_queue_wakes > wakes_before);
    assert(socket->tx_len == NET_SOCKET_TX_CAP - 1u);
    assert(net_socket_poll_fd(socket->handle, 0, POLLOUT) & POLLOUT);
    assert(task_inet_write(&file, payload, 1) == 1);
    assert(wait_queue_removes > 0);
    net_socket_clear(socket);
    advance_poll_clock = false;
}

static void test_tcp_peer_window_and_persist(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 8, 1000, true);
    struct reliefos_net_socket_io request = {0};
    uint8_t payload[5000];
    unsigned before;
    assert(socket);
    /* Isolate peer-window limits from the separately tested Nagle delay. */
    int nodelay = 1;
    assert(!net_socket_nodelay(socket->handle, true, &nodelay));
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51002;
    socket->remote_port = 8001;
    socket->local_seq = socket->acked_seq = 12000;
    socket->remote_seq = 22000;
    socket->peer_window = 2000;
    socket->peer_window_valid = true;
    socket->tx_cwnd = 3u * NET_TCP_MSS;
    __builtin_memset(payload, 0x5a, sizeof(payload));
    request.socket = socket->handle;
    request.buffer = payload;
    request.length = sizeof(payload);
    before = sent_count;
    assert(net_socket_send(&request, 0) == 0 && request.transferred == sizeof(payload));
    assert(sent_count == before + 2);
    assert(socket->tx_sent == 2000);
    assert(net_get_u32(sent_frames[before % 128u] + 38) == 12000);
    assert(net_get_u32(sent_frames[(before + 1u) % 128u] + 38) ==
           12000u + NET_TCP_MSS);
    assert(net_get_u16(sent_frames[(before + 1u) % 128u] + 16) - 40u ==
           2000u - NET_TCP_MSS);
    net_socket_handle_tcp(socket, socket->remote_seq, socket->acked_seq + 100u,
        0, TCP_FLAG_ACK, NULL, 0);
    net_poll_packets();
    assert(socket->peer_window == 0 && socket->tx_sent == 1900);

    net_socket_clear(socket);
    socket = net_socket_alloc(NULL, 8, 1000, true);
    assert(socket);
    assert(!net_socket_nodelay(socket->handle, true, &nodelay));
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51003;
    socket->remote_port = 8002;
    socket->local_seq = socket->acked_seq = 33000;
    socket->remote_seq = 44000;
    socket->peer_window = 0;
    socket->peer_window_valid = true;
    socket->tx_cwnd = 3u * NET_TCP_MSS;
    request.socket = socket->handle;
    request.buffer = payload;
    request.length = 8;
    before = sent_count;
    assert(net_socket_send(&request, 0) == 0 && request.transferred == 8);
    assert(sent_count == before);
    now_ms += NET_TCP_INITIAL_RTO_MS - 1u;
    net_poll_packets();
    assert(sent_count == before);
    ++now_ms;
    net_poll_packets();
    assert(sent_count == before + 1);
    assert(net_get_u32(sent_frame + 38) == 33000);
    assert(net_get_u16(sent_frame + 16) - 40u == 1);
    assert(sent_frame[54] == payload[0]);
    net_socket_handle_tcp(socket, socket->remote_seq, socket->acked_seq,
        0, TCP_FLAG_ACK, NULL, 0);
    now_ms += NET_TCP_INITIAL_RTO_MS;
    net_poll_packets();
    assert(sent_count == before + 2);
    assert(net_get_u32(sent_frame + 38) == 33000);
    assert(net_get_u16(sent_frame + 16) - 40u == 1);
    now_ms += NET_TCP_INITIAL_RTO_MS * 2u - 1u;
    net_poll_packets();
    assert(sent_count == before + 2);
    ++now_ms;
    net_poll_packets();
    assert(sent_count == before + 3);
    assert(net_get_u32(sent_frame + 38) == 33000);
    assert(net_get_u16(sent_frame + 16) - 40u == 1);
    net_socket_handle_tcp(socket, socket->remote_seq, socket->acked_seq,
        4096, TCP_FLAG_ACK, NULL, 0);
    net_poll_packets();
    assert(socket->peer_window == 4096 && socket->tx_sent == 8);
    assert(sent_count == before + 4);
    assert(net_get_u32(sent_frame + 38) == 33001);
    assert(net_get_u16(sent_frame + 16) - 40u == 7);
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq,
        4096, TCP_FLAG_ACK, NULL, 0);
    assert(socket->tx_sent == 0 && socket->tx_len == 0);
    net_socket_clear(socket);
}

/** @brief Check TCP_NODELAY changes actual short-segment transmission.
 * ACK, full-MSS, close and peer-window boundaries remain protocol decisions.
 */
static void test_tcp_nodelay(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 36, 1000, true);
    assert(socket);
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f; socket->remote_ip = 0x0a250002;
    socket->ifindex = 2; socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51016; socket->remote_port = 8015;
    socket->local_seq = socket->acked_seq = 125000;
    socket->remote_seq = 126000;
    socket->peer_window_valid = true; socket->peer_window = 65535;
    int value = -1; socklen_t size = sizeof(value);
    assert(!inet_socket_option(false, SOL_TCP, TCP_NODELAY,
        (uintptr_t)&value, (uintptr_t)&size, socket->handle));
    assert(value == 0 && size == sizeof(value));
    uint8_t payload[NET_TCP_MSS]; memset(payload, 0x57, sizeof(payload));
    struct reliefos_net_socket_io request = {
        .socket=socket->handle, .buffer=payload, .length=1};
    unsigned before = sent_count;
    assert(!net_socket_send(&request, 0) && request.transferred == 1);
    assert(sent_count == before + 1 && socket->tx_sent == 1);
    assert(!net_socket_send(&request, 0) && request.transferred == 1);
    assert(sent_count == before + 1 && socket->tx_sent == 1 && socket->tx_len == 2);
    value = -7;
    assert(!inet_socket_option(true, SOL_TCP, TCP_NODELAY,
        (uintptr_t)&value, sizeof(value), socket->handle));
    assert(sent_count == before + 2 && socket->tx_sent == 2);
    assert(net_get_u32(sent_frame + 38) == 125001 && sent_frame[54] == payload[0]);
    value = 0;
    assert(!net_socket_nodelay(socket->handle, false, &value) && value == 1);
    value = 0;
    assert(!net_socket_nodelay(socket->handle, true, &value));
    assert(!net_socket_send(&request, 0) && request.transferred == 1);
    assert(sent_count == before + 2 && socket->tx_sent == 2 && socket->tx_len == 3);
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq,
        65535, TCP_FLAG_ACK, NULL, 0);
    net_poll_packets();
    assert(sent_count == before + 3 && socket->tx_sent == 1 && socket->tx_len == 1);
    request.length = sizeof(payload);
    assert(!net_socket_send(&request, 0) && request.transferred == sizeof(payload));
    assert(sent_count == before + 4 && socket->tx_sent == sizeof(payload) + 1);
    socket->peer_window = 0;
    request.length = 1;
    assert(!net_socket_send(&request, 0) && request.transferred == 1);
    value = 1;
    assert(!net_socket_nodelay(socket->handle, true, &value));
    assert(sent_count == before + 4 && socket->tx_sent == sizeof(payload) + 1);
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq,
        65535, TCP_FLAG_ACK, NULL, 0);
    net_poll_packets();
    assert(sent_count == before + 5 && socket->tx_sent == 1 && socket->tx_len == 1);
    value = 0;
    assert(!net_socket_nodelay(socket->handle, true, &value));
    assert(!net_socket_send(&request, 0) && request.transferred == 1);
    assert(sent_count == before + 5 && socket->tx_len == 2);
    assert(!net_socket_shutdown_fd(socket->handle, SHUT_WR));
    net_poll_packets();
    assert(sent_count == before + 6 && socket->tx_sent == 2);
    assert(!(sent_frame[47] & TCP_FLAG_FIN));
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq,
        65535, TCP_FLAG_ACK, NULL, 0);
    net_poll_packets();
    assert(socket->fin_sent && (sent_frame[47] & TCP_FLAG_FIN));
    net_socket_clear(socket);
    assert(buffers == 0);
    puts("[tcp-nodelay] PASS Nagle delay, NODELAY flush, ACK/full-MSS release, peer window and close");
}

static void test_tcp_timeouts_and_read_errors(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 9, 1000, true);
    struct task_file file = {0};
    struct linux_timeval timeout = {.tv_sec = 0, .tv_usec = 25000};
    struct linux_timeval observed = {0};
    socklen_t option_length = sizeof(timeout);
    uint8_t byte = 0;
    assert(socket);
    current_task.socket_io_deadline = 0;
    current_task.socket_io_timed = false;
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51004;
    socket->remote_port = 8003;
    socket->local_seq = socket->acked_seq = 55000;
    socket->remote_seq = 66000;
    socket->peer_window_valid = true;
    socket->peer_window = 65535;
    file.flags = TASK_FILE_FLAG_SOCKET | TASK_FILE_FLAG_SOCKET_INET | RELIEFOS_O_RDWR;
    file.aux = (uint32_t)socket->handle;

    assert(net_socket_get_timeout_ticks(socket->handle, true) == UINT64_MAX);
    assert(net_socket_get_timeout_ticks(socket->handle, false) == UINT64_MAX);
    assert(inet_socket_option(true, SOL_SOCKET, SO_SNDTIMEO,
                              (uintptr_t)&timeout, sizeof(timeout),
                              socket->handle) == 0);
    assert(net_socket_get_timeout_ticks(socket->handle, true) == 3);
    assert(inet_socket_option(false, SOL_SOCKET, SO_SNDTIMEO,
                              (uintptr_t)&observed, (uintptr_t)&option_length,
                              socket->handle) == 0);
    assert(observed.tv_sec == 0 && observed.tv_usec == 30000);
    timeout = (struct linux_timeval){0, 0};
    assert(inet_socket_option(true, SOL_SOCKET, SO_SNDTIMEO_NEW,
                              (uintptr_t)&timeout, sizeof(timeout),
                              socket->handle) == 0);
    assert(net_socket_get_timeout_ticks(socket->handle, true) == UINT64_MAX);

    socket->tx_len = NET_SOCKET_TX_CAP;
    timeout = (struct linux_timeval){0, 30000};
    assert(inet_socket_option(true, SOL_SOCKET, SO_SNDTIMEO,
                              (uintptr_t)&timeout, sizeof(timeout),
                              socket->handle) == 0);
    unsigned sleeps_before = sleep_deadlines;
    assert(net_socket_wait_writable(socket->handle) == 1);
    assert(sleep_deadlines == sleeps_before + 1);
    now_ms += 30;
    assert(net_socket_wait_writable(socket->handle) == -LINUX_EAGAIN);
    current_task.socket_io_deadline = 0;
    current_task.socket_io_timed = false;
    socket->tx_len = 0;

    timeout = (struct linux_timeval){0, 30000};
    assert(inet_socket_option(true, SOL_SOCKET, SO_RCVTIMEO,
                              (uintptr_t)&timeout, sizeof(timeout),
                              socket->handle) == 0);
    file.flags &= ~RELIEFOS_O_NONBLOCK;
    sleeps_before = sleep_deadlines;
    assert(task_inet_read(&file, &byte, 1) == KERNEL_SYSCALL_BLOCKED);
    assert(sleep_deadlines == sleeps_before + 1);
    now_ms += 30;
    assert(task_inet_read(&file, &byte, 1) == -LINUX_EAGAIN);
    current_task.socket_io_deadline = 0;
    current_task.socket_io_timed = false;

    socket->state = RELIEFOS_NET_TCP_CLOSED;
    socket->status = RELIEFOS_NET_STATUS_TCP_RESET;
    socket->error = LINUX_ECONNRESET;
    assert(task_inet_read(&file, &byte, 1) == -LINUX_ECONNRESET);
    net_socket_clear(socket);
}

static void test_negative_socket_timeout_seconds_clamp_to_immediate(void)
{
    struct net_socket *inet = net_socket_alloc(NULL, 35, 1000, true);
    struct kernel_wait_queue unix_wait = {0};
    struct task_file unix_file = {0};
    struct unix_socket unix = {
        .receive_timeout = UINT64_MAX,
        .send_timeout = UINT64_MAX,
    };
    struct linux_timeval timeout = {.tv_sec = -1, .tv_usec = 500000};
    struct linux_timeval observed = {0};
    socklen_t option_length = sizeof(observed);
    unsigned sleeps_before;
    assert(inet);
    inet->state = RELIEFOS_NET_TCP_ESTABLISHED;
    inet->local_ip = 0x0a25000f;
    inet->remote_ip = 0x0a250002;
    inet->ifindex = 2;
    inet->next_hop = inet->remote_ip;
    net_memcpy(inet->dst_mac, e1000_mac(), 6);
    inet->local_port = 51015;
    inet->remote_port = 8014;
    inet->local_seq = inet->acked_seq = 94000;
    inet->remote_seq = 104000;

    assert(inet_socket_option(true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout), inet->handle) == 0);
    assert(net_socket_get_timeout_ticks(inet->handle, false) == 0);
    assert(inet_socket_option(false, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&observed, (uintptr_t)&option_length, inet->handle) == 0);
    assert(observed.tv_sec == 0 && observed.tv_usec == 0);

    timeout = (struct linux_timeval){-1, 500000};
    assert(unix_socket_option(&unix, true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout)) == 0);
    assert(unix.receive_timeout == 0);
    option_length = sizeof(observed);
    observed = (struct linux_timeval){1, 1};
    assert(unix_socket_option(&unix, false, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&observed, (uintptr_t)&option_length) == 0);
    assert(observed.tv_sec == 0 && observed.tv_usec == 0);

    timeout = (struct linux_timeval){0, -1};
    assert(inet_socket_option(true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout), inet->handle) == -LINUX_EDOM);
    assert(unix_socket_option(&unix, true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout)) == -LINUX_EDOM);
    timeout = (struct linux_timeval){0, 1000000};
    assert(inet_socket_option(true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout), inet->handle) == -LINUX_EDOM);
    assert(unix_socket_option(&unix, true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout)) == -LINUX_EDOM);

    /* The all-zero form remains infinite even though the negative form is
     * exposed by getsockopt as the same (0, 0) timeval. */
    timeout = (struct linux_timeval){0, 0};
    assert(inet_socket_option(true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout), inet->handle) == 0);
    assert(net_socket_get_timeout_ticks(inet->handle, false) == UINT64_MAX);
    assert(unix_socket_option(&unix, true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout)) == 0);
    assert(unix.receive_timeout == UINT64_MAX);

    timeout = (struct linux_timeval){-1, 0};
    assert(inet_socket_option(true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout), inet->handle) == 0);
    current_task.socket_io_deadline = 0;
    current_task.socket_io_timed = false;
    sleeps_before = sleep_deadlines;
    assert(net_socket_wait_readable(inet->handle) == -LINUX_EAGAIN);
    assert(current_task.socket_io_timed && sleep_deadlines == sleeps_before);

    assert(unix_socket_option(&unix, true, SOL_SOCKET, SO_RCVTIMEO,
        (uintptr_t)&timeout, sizeof(timeout)) == 0);
    current_task.socket_io_deadline = 0;
    current_task.socket_io_timed = false;
    assert(unix_block(&unix, &unix_file, &unix_wait, true, 0) == -LINUX_EAGAIN);
    assert(current_task.socket_io_timed && sleep_deadlines == sleeps_before);

    current_task.socket_io_deadline = 0;
    current_task.socket_io_timed = false;
    net_socket_clear(inet);
}

static void test_socket_registry_growth_and_legacy_snapshot(void)
{
    struct net_socket *sockets[24];
    struct reliefos_net_connection_info snapshot[RELIEFOS_NET_SOCKET_MAX];
    struct reliefos_net_connection_list request = {
        .capacity = RELIEFOS_NET_SOCKET_MAX,
        .entries = snapshot,
    };
    struct task viewer = {.role = RELIEFOS_AUTH_ROLE_ADMIN};
    for (unsigned i = 0; i < 24; ++i) {
        sockets[i] = net_socket_alloc(NULL, 100u + i, 1000u, true);
        assert(sockets[i]);
        for (unsigned j = 0; j < i; ++j) {
            assert(sockets[i] != sockets[j]);
            assert(sockets[i]->handle != sockets[j]->handle);
        }
        net_socket_pin_fd(sockets[i]->handle);
    }
    assert(net_connections(&request, &viewer) == 0);
    assert(request.count == 24);
    assert(snapshot[0].socket == sockets[0]->handle);
    assert(snapshot[RELIEFOS_NET_SOCKET_MAX - 1].socket ==
           sockets[RELIEFOS_NET_SOCKET_MAX - 1]->handle);
    for (unsigned i = 0; i < 24; ++i) net_socket_release_fd(sockets[i]->handle);
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1u;
    net_socket_gc();
    assert(buffers == 0);
}

static void test_tcp_release_then_owner_exit_drains_queued_bytes(void)
{
    const uint32_t owner_pid = 27;
    uint8_t payload[NET_TCP_MSS * 4u + 37u];
    struct net_socket *socket = net_socket_alloc(NULL, owner_pid, 1000, true);
    struct task_file file = {0};
    struct reliefos_net_socket_io request = {0};
    uint32_t initial_seq = 71000;
    uint32_t length = sizeof(payload);
    uint32_t verified = 0;
    unsigned sent_before;
    assert(socket);
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51010;
    socket->remote_port = 8009;
    socket->local_seq = socket->acked_seq = initial_seq;
    socket->remote_seq = 81000;
    socket->peer_window = 65535;
    socket->peer_window_valid = true;
    socket->tx_cwnd = 3u * NET_TCP_MSS;
    net_socket_pin_fd(socket->handle);
    file.flags = TASK_FILE_FLAG_SOCKET_INET | RELIEFOS_O_NONBLOCK;
    file.aux = (uint32_t)socket->handle;
    for (uint32_t i = 0; i < length; ++i) payload[i] = (uint8_t)(i % 251u);

    sent_before = sent_count;
    assert(task_inet_write(&file, payload, length) == (int)length);
    assert(socket->tx_len == length && socket->tx_sent > 0 &&
           socket->tx_sent < socket->tx_len);
    net_socket_release_fd(socket->handle);
    assert(!socket->fd_owned && socket->fin_pending);
    net_close_owner_sockets(owner_pid);
    assert(socket->state == RELIEFOS_NET_TCP_ESTABLISHED);
    assert(socket->tx_len == length && socket->tx_sent > 0);

    unsigned maintenance_sent = sent_count;
    for (unsigned retries = 0; socket->tx_len && retries < 16; ++retries) {
        uint32_t ack;
        assert(socket->tx_sent > 0);
        ack = socket->acked_seq + socket->tx_sent;
        net_socket_handle_tcp(socket, socket->remote_seq, ack, 65535,
            TCP_FLAG_ACK, NULL, 0);
        /* Simulate a timer boundary after process exit. No descriptor or
         * socket syscall is made to advance the accepted queue or FIN. */
        now_ms += 10;
        net_tcp_maintenance();
        assert(sent_count > maintenance_sent);
        maintenance_sent = sent_count;
    }
    assert(socket->tx_len == 0 && socket->tx_sent == 0);
    assert(socket->acked_seq == initial_seq + length);
    assert(socket->tx_bytes == length);
    assert(socket->fin_sent && socket->state == RELIEFOS_NET_TCP_TIME_WAIT);
    net_close_owner_sockets(owner_pid);
    assert(socket->state == RELIEFOS_NET_TCP_TIME_WAIT);

    for (unsigned i = sent_before; i < sent_count; ++i) {
        uint32_t index = i % 128u;
        uint8_t *frame = sent_frames[index];
        uint32_t frame_payload = net_get_u16(frame + 16) - 40u;
        if (frame[47] & TCP_FLAG_FIN) {
            assert(verified == length);
            continue;
        }
        assert(frame_payload > 0 && verified + frame_payload <= length);
        assert(net_get_u32(frame + 38) == initial_seq + verified);
        assert(!__builtin_memcmp(frame + 54, payload + verified, frame_payload));
        verified += frame_payload;
    }
    assert(verified == length);
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq, 65535,
        TCP_FLAG_ACK, NULL, 0);
    net_tcp_service_sockets();
    assert(socket->fin_acked);
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1u;
    net_socket_gc();
    assert(buffers == 0);
}

static void test_tcp_fin_retransmit_ack_and_half_close(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 31, 1000, true);
    struct reliefos_net_socket_io request = {0};
    uint8_t received[8] = {0};
    uint8_t peer_data[] = {0x41, 0x42, 0x43};
    unsigned before;
    uint32_t fin_sequence;
    int32_t handle;
    assert(socket);
    handle = socket->handle;
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51011;
    socket->remote_port = 8010;
    socket->local_seq = socket->acked_seq = 91000;
    socket->remote_seq = 101000;
    socket->peer_window = 65535;
    socket->peer_window_valid = true;
    net_socket_pin_fd(socket->handle);

    /* A write-side half-close still permits the peer's response stream. */
    assert(net_socket_shutdown_fd(socket->handle, SHUT_WR) == 0);
    assert(socket->fin_pending && socket->fin_sent);
    assert(socket->state == RELIEFOS_NET_TCP_TIME_WAIT);
    fin_sequence = socket->local_seq - 1u;
    assert(net_tcp_maintenance_pending());
    assert(!(net_socket_poll_fd(socket->handle, 0, POLLIN) & POLLHUP));

    /* Dropping the original FIN must retransmit the same sequence byte. */
    before = sent_count;
    now_ms += NET_TCP_INITIAL_RTO_MS - 1u;
    net_tcp_service_sockets();
    assert(sent_count == before);
    ++now_ms;
    net_tcp_service_sockets();
    assert(sent_count == before + 1u);
    assert(sent_frame[47] & TCP_FLAG_FIN);
    assert(net_get_u32(sent_frame + 38) == fin_sequence);

    /* A duplicate ACK that omits FIN must leave it outstanding for RTO. */
    net_socket_handle_tcp(socket, socket->remote_seq, fin_sequence, 65535,
        TCP_FLAG_ACK, NULL, 0);
    assert(net_tcp_maintenance_pending());
    now_ms += NET_TCP_INITIAL_RTO_MS * 2u - 1u;
    net_tcp_service_sockets();
    assert(sent_count == before + 1u);
    ++now_ms;
    net_tcp_service_sockets();
    assert(sent_count == before + 2u);
    assert((sent_frame[47] & TCP_FLAG_FIN) &&
           net_get_u32(sent_frame + 38) == fin_sequence);

    /* An ACK-only segment may complete the FIN without inventing EOF. */
    net_socket_handle_tcp(socket, socket->remote_seq, fin_sequence + 1u, 65535,
        TCP_FLAG_ACK, NULL, 0);
    assert(socket->fin_acked && socket->rx_len == 0);
    net_tcp_service_sockets();
    assert(!net_tcp_maintenance_pending());
    assert(!(net_socket_poll_fd(socket->handle, 0, POLLHUP) & POLLHUP));

    /* The read half remains active after the local FIN is acknowledged. */
    net_socket_handle_tcp(socket, socket->remote_seq, fin_sequence + 1u, 65535,
        TCP_FLAG_ACK, peer_data, sizeof(peer_data));
    assert(socket->rx_len == sizeof(peer_data));
    assert(socket->fin_received == 0);
    assert(net_socket_poll_fd(socket->handle, 0, POLLIN) & POLLIN);
    assert(!(net_socket_poll_fd(socket->handle, 0, POLLIN) & POLLHUP));
    request.socket = socket->handle;
    request.buffer = received;
    request.length = sizeof(received);
    assert(net_socket_recv(&request, 0) == 0);
    assert(request.transferred == sizeof(peer_data));
    assert(!__builtin_memcmp(received, peer_data, sizeof(peer_data)));
    assert(!(net_socket_poll_fd(socket->handle, 0, POLLIN) & POLLHUP));

    /* A peer FIN is the only event that turns the read side into EOF. */
    net_socket_handle_tcp(socket, socket->remote_seq, fin_sequence + 1u, 65535,
        TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    assert(socket->fin_received && socket->state == RELIEFOS_NET_TCP_TIME_WAIT);
    assert((net_socket_poll_fd(socket->handle, 0, POLLIN) &
            (POLLIN | POLLHUP)) == (POLLIN | POLLHUP));
    request.transferred = 99;
    request.length = 1;
    assert(net_socket_recv(&request, 0) == 0 && request.transferred == 0);

    /* Close ownership and age the hold while FIN ACK was already received. */
    net_socket_release_fd(socket->handle);
    assert(!socket->fd_owned);
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1u;
    net_socket_gc();
    assert(!net_socket_find(handle, 0, 1));
    assert(buffers == 0);
}

static void test_tcp_peer_half_close_allows_reply(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 34, 1000, true);
    struct reliefos_net_socket_io request = {0};
    uint8_t reply[] = {0x51, 0x52, 0x53, 0x54};
    uint8_t received = 0;
    int32_t handle;
    uint32_t reply_sequence;
    assert(socket);
    handle = socket->handle;
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51014;
    socket->remote_port = 8013;
    socket->local_seq = socket->acked_seq = 93000;
    socket->remote_seq = 103000;
    socket->peer_window = 65535;
    socket->peer_window_valid = true;
    net_socket_pin_fd(handle);

    /* Peer SHUT_WR gives EOF on reads while leaving our write side open. */
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq, 65535,
        TCP_FLAG_FIN | TCP_FLAG_ACK, NULL, 0);
    assert(socket->fin_received && socket->state == RELIEFOS_NET_TCP_TIME_WAIT);
    request.socket = handle;
    request.buffer = &received;
    request.length = 1;
    assert(net_socket_recv(&request, 0) == 0 && request.transferred == 0);
    short ready = net_socket_poll_fd(handle, 0,
                                     POLLIN | POLLOUT | POLLRDHUP);
    assert((ready & (POLLIN | POLLOUT | POLLRDHUP)) ==
           (POLLIN | POLLOUT | POLLRDHUP));
    assert(!(ready & POLLHUP));

    request.buffer = reply;
    request.length = sizeof(reply);
    reply_sequence = socket->local_seq;
    assert(net_socket_send(&request, 0) == 0);
    assert(request.status == RELIEFOS_NET_STATUS_OK);
    assert(request.transferred == sizeof(reply));
    now_ms += 10;
    net_tcp_maintenance();
    assert(socket->tx_sent == sizeof(reply));
    assert(net_get_u32(sent_frame + 38) == reply_sequence);
    assert(net_get_u16(sent_frame + 16) - 40u == sizeof(reply));
    assert(!__builtin_memcmp(sent_frame + 54, reply, sizeof(reply)));

    /* Our own SHUT_WR queues a FIN after the accepted reply bytes. */
    assert(net_socket_shutdown_fd(handle, SHUT_WR) == 0);
    assert(socket->shutdown_write && socket->fin_pending && !socket->fin_sent);
    ready = net_socket_poll_fd(handle, 0, POLLIN | POLLOUT | POLLRDHUP);
    assert((ready & (POLLIN | POLLOUT | POLLRDHUP | POLLHUP)) ==
           (POLLIN | POLLOUT | POLLRDHUP | POLLHUP));
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq, 65535,
        TCP_FLAG_ACK, NULL, 0);
    assert(socket->tx_len == 0 && socket->tx_sent == 0);
    now_ms += 10;
    net_tcp_maintenance();
    assert(socket->fin_sent && !socket->fin_acked);
    assert(sent_frame[47] & TCP_FLAG_FIN);
    assert(net_get_u32(sent_frame + 38) == reply_sequence + sizeof(reply));

    /* The FIN remains active until acknowledged, then owner exit can collect it. */
    assert(net_tcp_maintenance_pending());
    net_socket_handle_tcp(socket, socket->remote_seq, socket->local_seq, 65535,
        TCP_FLAG_ACK, NULL, 0);
    assert(socket->fin_acked);
    now_ms += 10;
    net_tcp_maintenance();
    assert(!net_tcp_maintenance_pending());
    net_socket_release_fd(handle);
    net_close_owner_sockets(34);
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1u;
    net_socket_gc();
    assert(!net_socket_find(handle, 0, 1));
    assert(buffers == 0);
}

static void test_tcp_unacknowledged_fin_is_not_reclaimed(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 32, 1000, true);
    int32_t handle;
    assert(socket);
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51012;
    socket->remote_port = 8011;
    socket->local_seq = socket->acked_seq = 92000;
    socket->remote_seq = 102000;
    socket->peer_window = 65535;
    socket->peer_window_valid = true;
    assert(net_socket_shutdown_fd(socket->handle, SHUT_WR) == 0);
    assert(socket->fin_sent && socket->tx_sent == 0);
    handle = socket->handle;
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1u;
    net_socket_gc();
    assert(socket->used && net_socket_find(handle, 0, 1) == socket);
    assert(net_tcp_maintenance_pending());
    /* FIN retry exhaustion is an explicit protocol failure and may retire it. */
    socket->tx_retries = NET_TCP_MAX_RETRANSMITS;
    socket->tx_rto_ms = NET_TCP_MAX_RTO_MS;
    socket->tx_retransmit_deadline = now_ms;
    net_tcp_service_sockets();
    assert(socket->state == RELIEFOS_NET_TCP_CLOSED);
    assert(socket->error == LINUX_ETIMEDOUT);
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1u;
    net_socket_gc();
    assert(buffers == 0);
}

static void test_tcp_out_of_window_segment_cannot_ack_data(void)
{
    struct net_socket *socket = net_socket_alloc(NULL, 33, 1000, true);
    uint32_t original_seq;
    uint32_t original_ack;
    uint32_t original_window;
    assert(socket);
    socket->state = RELIEFOS_NET_TCP_ESTABLISHED;
    socket->local_ip = 0x0a25000f;
    socket->remote_ip = 0x0a250002;
    socket->ifindex = 2;
    socket->next_hop = socket->remote_ip;
    net_memcpy(socket->dst_mac, e1000_mac(), 6);
    socket->local_port = 51013;
    socket->remote_port = 8012;
    socket->local_seq = 30008;
    socket->acked_seq = 30000;
    socket->remote_seq = 40000;
    socket->peer_window = 2345;
    socket->peer_window_valid = true;
    socket->tx_len = 8;
    socket->tx_sent = 8;
    socket->tx_retransmit_deadline = now_ms + NET_TCP_INITIAL_RTO_MS;
    net_socket_work_schedule(socket);
    original_seq = socket->local_seq;
    original_ack = socket->acked_seq;
    original_window = socket->peer_window;

    net_socket_handle_tcp(socket, socket->remote_seq + NET_SOCKET_RX_CAP + 1u,
        socket->local_seq, 0, TCP_FLAG_ACK, NULL, 0);

    assert(socket->local_seq == original_seq);
    assert(socket->acked_seq == original_ack);
    assert(socket->tx_len == 8 && socket->tx_sent == 8);
    assert(socket->peer_window == original_window);
    net_socket_clear(socket);
}

static void test_tcp_route_gateway_change(void)
{
    struct reliefos_net_config saved = net_config;
    const uint8_t first_mac[6] = {2,1,2,3,4,5};
    const uint8_t second_mac[6] = {2,6,7,8,9,10};
    net_config.gateway_ip = 0x0a250002;
    net_arp_store_on(NULL, 2, 0x0a250002, first_mac);
    net_arp_store_on(NULL, 2, 0x0a250003, second_mac);
    struct net_socket *socket = net_socket_alloc(NULL, 7, 1000, true);
    assert(socket);
    socket->local_ip = net_config.local_ip;
    socket->remote_ip = 0x08080808;
    socket->local_port = 55050;
    socket->remote_port = 80;
    socket->ifindex = 2;
    memcpy(socket->dst_mac, first_mac, 6);
    assert(net_send_tcp_socket(socket, 1, 1, TCP_FLAG_ACK, NULL, 0) >= 0);
    assert(!memcmp(sent_frame, first_mac, 6));
    net_config.gateway_ip = 0x0a250003;
    assert(net_send_tcp_socket(socket, 1, 1, TCP_FLAG_ACK, NULL, 0) >= 0);
    assert(!memcmp(sent_frame, second_mac, 6));
    net_socket_clear(socket);
    net_config = saved;
}

static void test_tcp_bound_device_local_delivery(void)
{
    struct net_socket *listener = net_socket_alloc(NULL, 7, 1000, true);
    struct net_socket *client = net_socket_alloc(NULL, 7, 1000, true);
    assert(listener && client);
    uint32_t index = 2;
    assert(!net_socket_bound_device(listener->handle, true, &index));
    assert(!tcp_bind_port(listener, net_config.local_ip, 55051));
    assert(!net_socket_listen_fd(listener->handle, 2));
    assert(net_socket_connect_fd(client->handle, net_config.local_ip, 55051, true) == -LINUX_EINPROGRESS);
    for (unsigned pass = 0; pass < 8 && net_tcp_loop_pending(); ++pass)
        net_tcp_loop_service();
    assert(client->state == RELIEFOS_NET_TCP_ESTABLISHED);
    int child_handle = net_socket_accept_peek(listener->handle);
    assert(child_handle > 0);
    struct net_socket *child = net_socket_find(child_handle, 0, 1);
    assert(child && child->bound_ifindex == 2 && child->ifindex == 2);
    assert(client->window_scale_negotiated && client->peer_window_scale == 3);
    assert(child->window_scale_negotiated && child->peer_window_scale == 3);
    assert(client->rx_window <= NET_SOCKET_RX_CAP &&
           client->rx_window >= NET_SOCKET_RX_CAP - NET_TCP_MSS);
    assert(child->peer_window == client->rx_window);
    assert(net_send_tcp_socket(child, child->local_seq, child->remote_seq,
                               TCP_FLAG_ACK, NULL, 0) >= 0);
    assert(child->rx_window <= NET_SOCKET_RX_CAP &&
           child->rx_window >= NET_SOCKET_RX_CAP - NET_TCP_MSS);
    net_socket_handle_tcp(child, child->remote_seq, child->local_seq, 1,
                          TCP_FLAG_ACK, NULL, 0);
    assert(child->peer_window == 8);
    net_socket_clear(child);
    net_socket_clear(client);
    net_socket_clear(listener);
}

/** @brief Validate option framing, shift clamping, and absent-scale behavior. */
static void test_tcp_window_scale_options(void)
{
    uint8_t tcp[28] = {0};
    uint16_t mss;
    uint8_t shift;
    bool present;

    tcp[20] = 2;
    tcp[21] = 4;
    net_put_u16(tcp + 22, 1440);
    tcp[24] = 1;
    tcp[25] = 3;
    tcp[26] = 3;
    tcp[27] = UINT8_MAX;
    assert(net_tcp_parse_syn_options(tcp, sizeof(tcp), &mss, &shift,
                                     &present));
    assert(mss == 1440 && shift == NET_TCP_WINDOW_SCALE_MAX && present);

    tcp[20] = 1;
    tcp[21] = 3;
    tcp[22] = 0;
    assert(!net_tcp_parse_syn_options(tcp, 24, &mss, &shift, &present));

    tcp[20] = 3;
    tcp[21] = 4;
    tcp[22] = 0;
    tcp[23] = 3;
    assert(net_tcp_parse_syn_options(tcp, 24, &mss, &shift, &present));
    assert(mss == 1220 && !shift && !present);
}

/** @brief Exercise active and passive IPv6 Window Scale negotiation. */
static void test_tcp_ipv6_window_scale(void)
{
    const struct in6_addr local = {.s6_addr =
        {0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
    const struct in6_addr peer = {.s6_addr =
        {0x20, 1, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}};
    uint8_t segment[28] = {0};
    ipv6_passive_options = true;

    struct net_socket *active = net_socket_alloc(NULL, 45, 1000, true);
    assert(active);
    active->ipv6 = true;
    active->state = RELIEFOS_NET_TCP_SYN_SENT;
    active->local6 = local;
    active->remote6 = peer;
    active->local_port = 51061;
    active->remote_port = 443;
    active->local_seq = 1001;
    active->acked_seq = 1000;
    active->ifindex = 2;
    active->mtu6 = 1280;
    assert(net_send_tcp_socket(active, 1000, 0, TCP_FLAG_SYN, NULL, 0) >= 0);
    assert(ipv6_sent_segment_length == 28 && ipv6_sent_segment[12] == 0x70);
    assert(ipv6_sent_segment[25] == 3 && ipv6_sent_segment[26] == 3 &&
           ipv6_sent_segment[27] == NET_TCP_DEFAULT_WINDOW_SCALE);

    net_put_u16(segment, active->remote_port);
    net_put_u16(segment + 2, active->local_port);
    net_put_u32(segment + 4, 7000);
    net_put_u32(segment + 8, active->local_seq);
    segment[12] = 0x70;
    segment[13] = TCP_FLAG_SYN | TCP_FLAG_ACK;
    net_put_u16(segment + 14, UINT16_MAX);
    segment[20] = 2;
    segment[21] = 4;
    net_put_u16(segment + 22, 1200);
    segment[24] = 1;
    segment[25] = 3;
    segment[26] = 3;
    segment[27] = 5;
    net_tcp6_input(NULL, &peer, &local, segment, 28, 2);
    assert(active->state == RELIEFOS_NET_TCP_ESTABLISHED);
    assert(active->window_scale_negotiated && active->peer_window_scale == 5);
    assert(ipv6_sent_segment_length == 20);
    assert((uint32_t)net_get_u16(ipv6_sent_segment + 14) <<
           NET_TCP_DEFAULT_WINDOW_SCALE <= NET_SOCKET_RX_CAP);

    __builtin_memset(segment, 0, 20);
    net_put_u16(segment, active->remote_port);
    net_put_u16(segment + 2, active->local_port);
    net_put_u32(segment + 4, 7001);
    net_put_u32(segment + 8, active->local_seq);
    segment[12] = 0x50;
    segment[13] = TCP_FLAG_ACK;
    net_put_u16(segment + 14, 1);
    net_tcp6_input(NULL, &peer, &local, segment, 20, 2);
    assert(active->peer_window == 32);
    net_socket_clear(active);

    struct net_socket *unscaled = net_socket_alloc(NULL, 45, 1000, true);
    assert(unscaled);
    unscaled->ipv6 = true;
    unscaled->state = RELIEFOS_NET_TCP_SYN_SENT;
    unscaled->local6 = local;
    unscaled->remote6 = peer;
    unscaled->local_port = 51062;
    unscaled->remote_port = 443;
    unscaled->local_seq = 2001;
    unscaled->acked_seq = 2000;
    unscaled->ifindex = 2;
    unscaled->mtu6 = 1280;
    __builtin_memset(segment, 0, 24);
    net_put_u16(segment, unscaled->remote_port);
    net_put_u16(segment + 2, unscaled->local_port);
    net_put_u32(segment + 4, 8000);
    net_put_u32(segment + 8, unscaled->local_seq);
    segment[12] = 0x60;
    segment[13] = TCP_FLAG_SYN | TCP_FLAG_ACK;
    net_put_u16(segment + 14, UINT16_MAX);
    segment[20] = 2;
    segment[21] = 4;
    net_put_u16(segment + 22, 1200);
    net_tcp6_input(NULL, &peer, &local, segment, 24, 2);
    assert(unscaled->state == RELIEFOS_NET_TCP_ESTABLISHED);
    assert(!unscaled->window_scale_negotiated && !unscaled->peer_window_scale);
    __builtin_memset(segment, 0, 20);
    net_put_u16(segment, unscaled->remote_port);
    net_put_u16(segment + 2, unscaled->local_port);
    net_put_u32(segment + 4, 8001);
    net_put_u32(segment + 8, unscaled->local_seq);
    segment[12] = 0x50;
    segment[13] = TCP_FLAG_ACK;
    net_put_u16(segment + 14, 1);
    net_tcp6_input(NULL, &peer, &local, segment, 20, 2);
    assert(unscaled->peer_window == 1);
    net_socket_clear(unscaled);

    struct net_socket *listener = net_socket_alloc(NULL, 45, 1000, true);
    assert(listener);
    listener->ipv6 = true;
    listener->state = NET_TCP_LISTEN;
    listener->local6 = local;
    listener->local_port = 51063;
    listener->backlog = 2;
    struct net_socket *passive = net_tcp_passive6(listener, &peer, &local,
        443, 2, 9000, UINT16_MAX, 1200, 4, true);
    assert(passive && passive->window_scale_negotiated &&
           passive->peer_window_scale == 4);
    assert(ipv6_sent_segment_length == 28 && ipv6_sent_segment[12] == 0x70);
    assert(ipv6_sent_segment[25] == 3 && ipv6_sent_segment[27] ==
           NET_TCP_DEFAULT_WINDOW_SCALE);
    assert(net_get_u16(ipv6_sent_segment + 14) == UINT16_MAX);
    net_socket_handle_tcp(passive, 9001, passive->local_seq, 1,
                          TCP_FLAG_ACK, NULL, 0);
    assert(passive->state == RELIEFOS_NET_TCP_ESTABLISHED &&
           passive->peer_window == 16);
    net_socket_clear(passive);
    net_socket_clear(listener);
    ipv6_passive_options = false;
}

static void test_tcp_matching_and_scope_isolation(void)
{
    struct net_socket *first = net_socket_alloc(NULL, 7, 1000, true);
    struct net_socket *second = net_socket_alloc(NULL, 7, 1000, true);
    assert(first && second);
    first->state = second->state = RELIEFOS_NET_TCP_ESTABLISHED;
    first->local_ip = second->local_ip = 0x0a25000f;
    first->remote_ip = second->remote_ip = 0x0a250002;
    first->local_port = second->local_port = 55052;
    first->remote_port = second->remote_port = 80;
    first->bound_ifindex = 2;
    second->bound_ifindex = 3;
    assert(net_socket_match(NULL, 2,0x0a250002,0x0a25000f,80,55052) == first);
    assert(net_socket_match(NULL, 3,0x0a250002,0x0a25000f,80,55052) == second);
    first->resolving_neighbor = true;
    unsigned before = sent_count;
    assert(net_send_tcp_socket(first,1,1,TCP_FLAG_ACK,NULL,0) == -LINUX_EAGAIN);
    net_socket_service(first);
    assert(sent_count == before);
    net_socket_clear(second);
    net_socket_clear(first);
    first = net_socket_alloc(NULL, 7,1000, true);
    assert(first && !net_socket_set_ipv6(first->handle,true));
    uint32_t index=2;
    assert(!net_socket_bound_device(first->handle,true,&index));
    struct sockaddr_in6 peer={.sin6_family=AF_INET6,.sin6_port=__builtin_bswap16(80),
        .sin6_scope_id=1,.sin6_addr={.s6_addr={0xfe,0x80,0,0,0,0,0,0,0,0,0,0,0,0,0,2}}};
    assert(net_socket_connect6_fd(first->handle,&peer,true) == -LINUX_EINVAL);
    net_socket_clear(first);
}


/* Removing the creating scope from tuple lookup, deferred input or proc must
 * break these exchanges even when both namespaces use identical four-tuples. */
static void drain_tcp_loop(void)
{
    for (unsigned pass = 0; pass < 32 && net_tcp_loop_pending(); ++pass)
        net_tcp_loop_service();
    assert(!net_tcp_loop_pending());
}

static struct net_socket *open_scoped_tcp(struct net_namespace *ns)
{
    current_task.net_ns = ns;
    struct reliefos_net_socket_open request = {
        .domain = RELIEFOS_NET_AF_INET, .type = RELIEFOS_NET_SOCK_STREAM};
    assert(!net_socket_open(&request, 7, 1000));
    assert(request.status == RELIEFOS_NET_STATUS_OK);
    net_socket_pin_fd(request.socket);
    assert(net_socket_namespace(request.socket) == ns);
    return net_socket_find(request.socket, 0, 1);
}

static void assert_tcp_proc_scope(struct net_namespace *ns, int present, int absent)
{
    current_task.net_ns = ns;
    char text[4096] = {0}, identity[64];
    struct text_stream stream = {.buffer = text, .capacity = sizeof(text) - 1};
    assert(!net_proc_emit(&stream, "tcp"));
    snprintf(identity, sizeof(identity), " %llu\n",
             (unsigned long long)((2ULL << 60) | (uint32_t)present));
    assert(strstr(text, identity));
    snprintf(identity, sizeof(identity), " %llu\n",
             (unsigned long long)((2ULL << 60) | (uint32_t)absent));
    assert(!strstr(text, identity));
}

static void test_tcp_creating_network(void)
{
    int baseline = buffers;
    struct task saved = current_task;
    struct net_namespace *spaces[2];
    struct net_socket *listeners[2], *clients[2], *children[2];
    for (unsigned i = 0; i < 2; ++i) {
        assert(!net_namespace_create(NULL, &spaces[i]));
        assert(!net_interface_set_up(spaces[i], NET_IF_LOOPBACK, true));
        listeners[i] = open_scoped_tcp(spaces[i]);
        clients[i] = open_scoped_tcp(spaces[i]);
        assert(!tcp_bind_port(listeners[i], 0x7f000001, 55100));
        assert(!net_socket_listen_fd(listeners[i]->handle, 2));
        assert(!tcp_bind_port(clients[i], 0x7f000001, 55101));
        uint32_t physical = 2;
        assert(!net_socket_bound_device(clients[i]->handle, true, &physical));
        physical = 0;
        assert(!net_socket_bound_device(clients[i]->handle, true, &physical));
    }
    current_task.net_ns = NULL;
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t references = spaces[i]->references;
        assert(net_socket_connect_fd(clients[i]->handle, 0x7f000001, 55100, true) == -LINUX_EINPROGRESS);
        assert(spaces[i]->references == references + 1); /* Queued SYN retains scope. */
    }
    drain_tcp_loop();
    for (unsigned i = 0; i < 2; ++i) {
        assert(clients[i]->state == RELIEFOS_NET_TCP_ESTABLISHED);
        int handle = net_socket_accept_peek(listeners[i]->handle);
        assert(handle > 0 && !net_socket_accept_commit(listeners[i]->handle, handle));
        children[i] = net_socket_find(handle, 0, 1);
        assert(net_socket_namespace(handle) == spaces[i]);
        assert(spaces[i]->references == 4); /* Caller, listener, client and child. */
    }
    for (unsigned i = 0; i < 2; ++i) {
        current_task.net_ns = spaces[1 - i];
        struct task_file file = {.flags = TASK_FILE_FLAG_SOCKET_INET | RELIEFOS_O_NONBLOCK,
                                 .aux = clients[i]->handle};
        const char *payload = i ? "second" : "first";
        assert(task_inet_write(&file, payload, 6) == 6);
        net_tcp_service_sockets();
        drain_tcp_loop();
        assert(!children[1 - i]->rx_len);
        file.aux = children[i]->handle;
        char data[6];
        assert(task_inet_read(&file, data, sizeof(data)) == 6);
        assert(!memcmp(data, payload, 6));
        drain_tcp_loop();
        assert_tcp_proc_scope(spaces[i], children[i]->handle, children[1 - i]->handle);
    }
    uint8_t packet[40] = {0x45}, source_mac[6] = {2,9,8,7,6,5};
    net_put_u32(packet + 12, 0x7f000001);
    net_put_u32(packet + 16, 0x7f000001);
    net_put_u16(packet + 20, 55100);
    net_put_u16(packet + 22, 55101);
    net_put_u32(packet + 24, clients[0]->remote_seq);
    packet[32] = 0x50;
    packet[33] = TCP_FLAG_RST;
    net_put_u16(packet + 36, net_tcp_checksum(0x7f000001, 0x7f000001, packet + 20, 20));
    net_handle_tcp_on(NULL, 2, packet, sizeof(packet), 20, 0x7f000001, source_mac, NULL);
    /* Driver detach is initial ingress ownership, even for an equal ifindex. */
    net_device_detached(NET_IF_LOOPBACK);
    for (unsigned i = 0; i < 2; ++i) {
        assert(clients[i]->state == RELIEFOS_NET_TCP_ESTABLISHED);
        assert(!net_socket_error(clients[i]->handle, false));
        net_socket_clear(children[i]);
        net_socket_clear(clients[i]);
        net_socket_clear(listeners[i]);
        assert(spaces[i]->references == 1);
        net_namespace_put(spaces[i]);
    }
    current_task = saved;
    assert(buffers == baseline);
    puts("PASS TCP creating-net IPv4 bind, handshake, accept, OFD data, proc, detach and queue references");
}

/* A queued frame must keep its namespace alive after both endpoints disappear,
 * and a down-loopback drop must release that last queue ownership. */
static void test_tcp_loopback_queue_lifetime(void)
{
    int baseline = buffers;
    struct task saved = current_task;
    struct net_namespace *ns;
    assert(!net_namespace_create(NULL, &ns));
    assert(!net_interface_set_up(ns, NET_IF_LOOPBACK, true));
    struct net_socket *listener = open_scoped_tcp(ns);
    struct net_socket *client = open_scoped_tcp(ns);
    assert(!tcp_bind_port(listener, 0x7f000001, 55102));
    assert(!net_socket_listen_fd(listener->handle, 1));
    assert(net_socket_connect_fd(client->handle, 0x7f000001, 55102, true) == -LINUX_EINPROGRESS);
    assert(ns->references == 4);
    for (unsigned i = 1; i < 32; ++i)
        assert(net_send_tcp_socket(client, 1, 1, TCP_FLAG_ACK, NULL, 0) >= 0);
    assert(ns->references == 35);
    assert(net_send_tcp_socket(client, 1, 1, TCP_FLAG_ACK, NULL, 0) == -LINUX_ENOBUFS);
    assert(ns->references == 35);
    net_socket_clear(client);
    net_socket_clear(listener);
    assert(ns->references == 33);
    assert(!net_interface_set_up(ns, NET_IF_LOOPBACK, false));
    net_namespace_put(ns);
    current_task = saved;
    drain_tcp_loop();
    assert(buffers == baseline && !net_sockets);
    puts("PASS TCP queued scope survives endpoints and queue-full failure and down-lo drop balance references");
}

static void test_tcp_legacy_scoped_connect(void)
{
    int baseline = buffers;
    struct task saved = current_task;
    struct net_namespace *ns;
    assert(!net_namespace_create(NULL, &ns));
    assert(!net_interface_set_up(ns, NET_IF_LOOPBACK, true));
    struct net_socket *listener = open_scoped_tcp(ns);
    struct net_socket *client = open_scoped_tcp(ns);
    struct net_socket *hostname = open_scoped_tcp(ns);
    assert(!tcp_bind_port(listener, 0x7f000001, 55103));
    assert(!net_socket_listen_fd(listener->handle, 1));
    current_task.net_ns = NULL;
    fixture_nic_ready = false;
    unsigned sends = sent_count, polls = network_poll_count;
    struct reliefos_net_socket_connect request = {
        .socket = hostname->handle, .host = "namespace.invalid", .port = 80, .timeout_ms = 10};
    assert(!net_socket_connect(&request, 7));
    assert(request.status == RELIEFOS_NET_STATUS_NO_ADDRESS);
    assert(net_socket_error(hostname->handle, true) == LINUX_ENETUNREACH);
    assert(sent_count == sends && network_poll_count == polls);
    request = (struct reliefos_net_socket_connect){
        .socket = client->handle, .host = "127.0.0.1", .port = 55103, .timeout_ms = 10};
    assert(!net_socket_connect(&request, 7));
    assert(request.status == RELIEFOS_NET_STATUS_OK);
    assert(request.local_ip == 0x7f000001 && request.remote_ip == 0x7f000001);
    assert(client->ifindex == NET_IF_LOOPBACK && sent_count == sends);
    int child = net_socket_accept_peek(listener->handle);
    assert(child > 0 && net_socket_namespace(child) == ns);
    net_socket_clear(net_socket_find(child, 0, 1));
    net_socket_clear(client);
    net_socket_clear(hostname);
    net_socket_clear(listener);
    drain_tcp_loop();
    assert(ns->references == 1);
    fixture_nic_ready = true;
    current_task = saved;
    net_namespace_put(ns);
    assert(buffers == baseline);
    puts("PASS legacy TCP uses creating-net numeric routes and rejects hostname without global resolver/NIC setup");
}

static void test_tcp_namespace_failures_and_owner(void)
{
    int baseline = buffers;
    struct task saved = current_task;
    struct user_namespace *owner, *sibling;
    assert(!user_namespace_create(&current_task, &owner));
    assert(!user_namespace_create(&current_task, &sibling));
    struct net_namespace *ns;
    assert(!net_namespace_create(owner, &ns));
    assert(!net_interface_set_up(ns, NET_IF_LOOPBACK, true));
    int before_socket = buffers;
    for (int fail = 0; fail < 3; ++fail) {
        allocation_fail_after = fail;
        assert(!net_socket_alloc(ns, 7, 1000, true));
        allocation_fail_after = -1;
        assert(ns->references == 1 && buffers == before_socket && !net_sockets);
    }
    current_task.user_ns = owner;
    current_task.cap_effective = 1ULL << CAP_NET_BIND_SERVICE;
    struct net_socket *allowed = open_scoped_tcp(ns);
    struct net_socket *denied = open_scoped_tcp(ns);
    struct net_socket *initial = open_scoped_tcp(NULL);
    current_task.net_ns = NULL;
    assert(!tcp_bind_port(allowed, 0x7f000001, 100));
    assert(tcp_bind_port(initial, 0, 100) == -LINUX_EACCES);
    current_task.user_ns = sibling;
    assert(tcp_bind_port(denied, 0x7f000001, 101) == -LINUX_EACCES);
    current_task.user_ns = owner;
    current_task.cap_effective = 0;
    assert(tcp_bind_port(denied, 0x7f000001, 101) == -LINUX_EACCES);
    int handle = denied->handle;
    net_socket_release_fd(handle);
    assert(!net_socket_find(handle, 0, 1));
    net_socket_release_fd(initial->handle);
    handle = allowed->handle;
    net_socket_release_fd(handle);
    assert(!net_socket_find(handle, 0, 1));
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1;
    net_socket_gc();
    assert(!net_sockets && ns->references == 1 && buffers == before_socket);
    net_namespace_put(ns);
    current_task = saved;
    user_namespace_put(owner);
    user_namespace_put(sibling);
    assert(buffers == baseline);
    puts("PASS TCP owner CAP_NET_BIND_SERVICE, staged ENOMEM and release/GC references");
}

/* Holding a closed listener's port until GC makes each resolved restart
 * report a spurious second LLMNR responder. No clock advance is allowed here. */
static void test_tcp_listener_restart_releases_binding(void)
{
    int baseline = buffers;
    struct task saved = current_task;
    struct net_namespace *isolated;
    assert(!net_namespace_create(NULL, &isolated));
    struct net_namespace *spaces[] = {NULL, isolated};
    for (unsigned scope = 0; scope < 2; ++scope) {
        for (unsigned family = 0; family < 2; ++family) {
            for (unsigned listening = 0; listening < 2; ++listening) {
                struct net_namespace *ns = spaces[scope];
                int before_socket = buffers;
                uint64_t references = isolated->references;
                struct sockaddr_in6 address = {.sin6_family = AF_INET6,
                    .sin6_port = __builtin_bswap16(5355)};
                struct net_socket *original = open_scoped_tcp(ns);
                int old_handle = original->handle;
                assert(!net_socket_set_ipv6(old_handle, family != 0));
                assert(!net_socket_bind6_fd(old_handle, &address));
                int reuse = 1;
                assert(!net_socket_reuse(old_handle, true, &reuse));
                if (listening) assert(!net_socket_listen_fd(old_handle, 8));

                struct net_socket *replacement = open_scoped_tcp(ns);
                int new_handle = replacement->handle;
                assert(!net_socket_set_ipv6(new_handle, family != 0));
                assert(net_socket_bind6_fd(new_handle, &address) == -LINUX_EADDRINUSE);
                /* A live original description keeps its port reserved. */
                assert(net_socket_find(old_handle, 0, 1));
                net_socket_release_fd(old_handle);
                assert(!net_socket_bind6_fd(new_handle, &address));
                assert(!net_socket_find(old_handle, 0, 1));
                assert(!net_socket_listen_fd(new_handle, 8));
                net_socket_release_fd(new_handle);
                assert(!net_socket_find(new_handle, 0, 1));
                assert(isolated->references == references && buffers == before_socket);
            }
        }
    }
    current_task = saved;
    net_namespace_put(isolated);
    assert(buffers == baseline);
    puts("PASS TCP IPv4/IPv6 listener restart releases ports, buffers and network references immediately");
}

/* Rejecting receive options, conflating their flags, or leaking reused state
 * breaks the stream socket contract used by systemd's IPv6 listeners. */
static void test_tcp_ipv6_receive_options(void)
{
    int baseline = buffers;
    struct net_socket *socket = net_socket_alloc(NULL, 7, 1000, true);
    assert(socket);
    int value = 1;
    assert(net_socket_ipv6_option(socket->handle, true, IPV6_RECVPKTINFO, &value) == -LINUX_ENOPROTOOPT);
    socket->ipv6 = true;
    const uint32_t options[] = {IPV6_RECVPKTINFO, IPV6_RECVHOPLIMIT};
    for (unsigned i = 0; i < 2; ++i) {
        value = -7;
        assert(!net_socket_ipv6_option(socket->handle, false, options[i], &value) && value == 0);
        const int inputs[] = {-3, 2, 0};
        const int expected[] = {1, 1, 0};
        for (unsigned j = 0; j < 3; ++j) {
            value = inputs[j];
            assert(!net_socket_ipv6_option(socket->handle, true, options[i], &value));
            assert(!net_socket_ipv6_option(socket->handle, false, options[i], &value));
            assert(value == expected[j]);
            assert(!net_socket_ipv6_option(socket->handle, false, options[1 - i], &value) && value == 0);
        }
    }
    value = 1;
    assert(!net_socket_ipv6_option(socket->handle, true, IPV6_RECVPKTINFO, &value));
    assert(!net_socket_ipv6_option(socket->handle, true, IPV6_RECVHOPLIMIT, &value));
    net_socket_clear(socket);
    socket = net_socket_alloc(NULL, 7, 1000, true);
    assert(socket);
    socket->ipv6 = true;
    for (unsigned i = 0; i < 2; ++i)
        assert(!net_socket_ipv6_option(socket->handle, false, options[i], &value) && value == 0);
    net_socket_clear(socket);
    assert(buffers == baseline);
    puts("PASS TCP IPv6 receive options default, normalize, remain independent and reset on reuse");
}

/** @brief Check IPv4 options through real TCP output and passive child allocation. */
static void test_tcp_ipv4_options(void)
{
    int baseline = buffers;
    struct net_socket *socket = net_socket_alloc(NULL, 7, 1000, true);
    assert(socket);
    int handle = socket->handle, value = -7;
    assert(!net_socket_ipv4_option(handle, false, IP_TTL, &value) && value == 64);
    assert(!net_socket_ipv4_option(handle, false, IP_MTU_DISCOVER, &value) && value == 1);
    assert(!net_socket_ipv4_option(handle, false, IP_PKTINFO, &value) && !value);
    assert(!net_socket_ipv4_option(handle, false, IP_RECVTTL, &value) && !value);
    assert(net_socket_ipv4_option(-1, false, IP_TTL, &value) == -LINUX_EBADF);
    assert(net_socket_ipv4_option(handle, true, IP_TTL, NULL) == -LINUX_EBADF);
    assert(net_socket_ipv4_option(handle, false, 999, &value) == -LINUX_ENOPROTOOPT);
    assert(net_socket_ipv4_option(handle, true, 999, &value) == -LINUX_ENOPROTOOPT);
    const int invalid_ttls[] = {-2, 0, 256};
    for (unsigned i = 0; i < 3; ++i) {
        value = invalid_ttls[i];
        assert(net_socket_ipv4_option(handle, true, IP_TTL, &value) == -LINUX_EINVAL);
        assert(!net_socket_ipv4_option(handle, false, IP_TTL, &value) && value == 64);
    }
    const int ttls[] = {1, 255, -1, 37};
    for (unsigned i = 0; i < 4; ++i) {
        value = ttls[i];
        assert(!net_socket_ipv4_option(handle, true, IP_TTL, &value));
        assert(!net_socket_ipv4_option(handle, false, IP_TTL, &value));
        assert(value == (ttls[i] == -1 ? 64 : ttls[i]));
    }
    value = -4;
    assert(!net_socket_ipv4_option(handle, true, IP_PKTINFO, &value));
    assert(!net_socket_ipv4_option(handle, false, IP_PKTINFO, &value) && value == 1);
    value = 2;
    assert(!net_socket_ipv4_option(handle, true, IP_RECVTTL, &value));
    assert(!net_socket_ipv4_option(handle, false, IP_RECVTTL, &value) && value == 1);
    socket->local_ip = net_config.local_ip; socket->remote_ip = 0x0a250002;
    socket->local_port = 55100; socket->remote_port = 80;
    socket->ifindex = 2; socket->next_hop = socket->remote_ip;
    memcpy(socket->dst_mac, e1000_mac(), 6);
    for (unsigned mapped = 0; mapped < 2; ++mapped) {
        socket->ipv6 = socket->mapped = mapped;
        for (int mode = 0; mode <= 5; ++mode) {
            value = mode;
            assert(!net_socket_ipv4_option(handle, true, IP_MTU_DISCOVER, &value));
            assert(!net_socket_ipv4_option(handle, false, IP_MTU_DISCOVER, &value) && value == mode);
            unsigned before = sent_count;
            assert(net_send_tcp_socket(socket, 1, 1, TCP_FLAG_ACK, NULL, 0) >= 0);
            assert(sent_count == before + 1 && sent_frame[22] == 37);
            assert(net_get_u16(sent_frame + 20) == ((mode == 2 || mode == 3) ? 0x4000 : 0));
            assert(!net_checksum(sent_frame + 14, 20));
        }
    }
    const int invalid_modes[] = {-1, 6};
    for (unsigned i = 0; i < 2; ++i) {
        value = invalid_modes[i];
        assert(net_socket_ipv4_option(handle, true, IP_MTU_DISCOVER, &value) == -LINUX_EINVAL);
        assert(!net_socket_ipv4_option(handle, false, IP_MTU_DISCOVER, &value) && value == 5);
    }
    value = 0;
    assert(!net_socket_ipv6_option(handle, true, IPV6_MTU_DISCOVER, &value));
    assert(!net_socket_ipv4_option(handle, false, IP_MTU_DISCOVER, &value) && value == 5);
    value = 17;
    assert(!net_socket_ipv6_option(handle, true, IPV6_UNICAST_HOPS, &value));
    assert(!net_socket_ipv4_option(handle, false, IP_TTL, &value) && value == 37);
    socket->state = NET_TCP_LISTEN; socket->backlog = 4;
    for (unsigned family = 0; family < 3; ++family) {
        socket->ipv6 = family != 0; socket->mapped = false;
        if (family) {
            value = family == 1 ? -2 : 0;
            assert(!net_socket_ipv6_option(handle, true, IPV6_RECVPKTINFO, &value));
            value = family == 2 ? 4 : 0;
            assert(!net_socket_ipv6_option(handle, true, IPV6_RECVHOPLIMIT, &value));
        }
        struct net_socket *child;
        if (family == 2) {
            const struct in6_addr peer = {.s6_addr = {0x20, 1, 0xdb, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2}};
            const struct in6_addr local = {.s6_addr = {0x20, 1, 0xdb, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}};
            ipv6_passive_options = true;
            child = net_tcp_passive6(socket, &peer, &local, 50001, 2, 1,
                                     65535, 1000, 0, false);
            ipv6_passive_options = false;
        } else {
            child = net_tcp_passive4_on(2, socket, 0x0a250002, net_config.local_ip,
                                        50001, e1000_mac(), 1, 65535, 1000,
                                        0, false);
        }
        assert(child);
        const uint32_t options[] = {IP_TTL, IP_MTU_DISCOVER, IP_PKTINFO, IP_RECVTTL};
        const int expected[] = {37, 5, 1, 1};
        for (unsigned i = 0; i < 4; ++i) {
            assert(!net_socket_ipv4_option(child->handle, false, options[i], &value));
            assert(value == expected[i]);
        }
        if (family) {
            assert(!net_socket_ipv6_option(child->handle, false, IPV6_RECVPKTINFO, &value));
            assert(value == (family == 1));
            assert(!net_socket_ipv6_option(child->handle, false, IPV6_RECVHOPLIMIT, &value));
            assert(value == (family == 2));
            value = family == 2;
            assert(!net_socket_ipv6_option(handle, true, IPV6_RECVPKTINFO, &value));
            value = family == 1;
            assert(!net_socket_ipv6_option(handle, true, IPV6_RECVHOPLIMIT, &value));
            assert(!net_socket_ipv6_option(child->handle, false, IPV6_RECVPKTINFO, &value));
            assert(value == (family == 1));
            assert(!net_socket_ipv6_option(child->handle, false, IPV6_RECVHOPLIMIT, &value));
            assert(value == (family == 2));
        }
        if (family < 2) {
            assert(sent_frame[22] == 37 && !net_get_u16(sent_frame + 20));
            value = 2;
            assert(!net_socket_ipv4_option(child->handle, true, IP_MTU_DISCOVER, &value));
            assert(net_send_tcp_socket(child, 2, 2, TCP_FLAG_ACK, NULL, 0) >= 0);
            assert(net_get_u16(sent_frame + 20) == 0x4000);
            assert(!net_socket_ipv4_option(handle, false, IP_MTU_DISCOVER, &value) && value == 5);
        }
        net_socket_clear(child);
    }
    value = 0;
    assert(!net_socket_ipv4_option(handle, true, IP_PKTINFO, &value));
    assert(!net_socket_ipv4_option(handle, true, IP_RECVTTL, &value));
    assert(!net_socket_ipv4_option(handle, false, IP_PKTINFO, &value) && !value);
    assert(!net_socket_ipv4_option(handle, false, IP_RECVTTL, &value) && !value);
    net_socket_clear(socket);
    assert(buffers == baseline);
    puts("PASS TCP IPv4 options, TTL/DF/checksum, mapped output and passive inheritance");
}

int main(void)
{
    static struct net_interface test_interface = {.index=2, .up=true,
        .config={.local_ip=0x0a25000f,.subnet_mask=0xffffff00,.gateway_ip=0x0a250002}};
    interfaces = &test_interface;
    struct net_socket *s = net_socket_alloc(NULL, 7, 1000, true);
    bool interface_was_up = net_interface_up;
    assert(s);
    net_interface_up = true;
    net_tcp_maintenance();
    assert(network_poll_count == 0); /* No work means no periodic NIC polling. */
    net_interface_up = interface_was_up;
    /* An open descriptor must survive idle GC and table pressure. */
    net_socket_pin_fd(s->handle);
    int handle = s->handle;
    now_ms = NET_SOCKET_CLOSE_HOLD_MS + 1;
    net_socket_gc();
    assert(net_socket_find(handle, 0, 1) == s);
    s->state = RELIEFOS_NET_TCP_ESTABLISHED;
    s->local_ip = 0x0a25000f; s->remote_ip = 0x0a250002;
    s->ifindex = 2;
    s->next_hop = s->remote_ip;
    net_memcpy(s->dst_mac, e1000_mac(), 6);
    s->local_port = 51000; s->remote_port = 8000;
    s->remote_seq = 500; s->local_seq = s->acked_seq = 100;
    s->rx_len = NET_SOCKET_RX_CAP - 2;
    const uint8_t bytes[] = {1, 2, 3, 4};
    net_socket_handle_tcp(s,
                          500, 100, 65535, TCP_FLAG_ACK, bytes, sizeof(bytes));
    assert(s->rx_len == NET_SOCKET_RX_CAP);
    assert(s->remote_seq == 502);
    assert(sent_length >= 54 && net_get_u16(sent_frame + 48) == 0);
    s->rx_len = 0;
    s->rx_window_valid = false; /* The fixture manually drained the receive ring. */
    net_socket_handle_tcp(s,
                          500, 100, 65535, TCP_FLAG_ACK, bytes, sizeof(bytes));
    assert(s->rx_len == 2 && s->remote_seq == 504 && s->rx[0] == 3 && s->rx[1] == 4);
    test_proc_network(s);
    test_tcp_peek(s);
    test_small_reads(s);
    test_window_edges(s);
    net_close_owner_sockets(7);
    assert(s->state == RELIEFOS_NET_TCP_ESTABLISHED);
    net_socket_release_fd(handle);
    assert(!s->fd_owned);
    assert(s->fin_sent && !s->fin_acked);
    net_socket_handle_tcp(s,
                          s->remote_seq, s->local_seq, 65535,
                          TCP_FLAG_ACK, NULL, 0);
    net_tcp_service_sockets();
    assert(s->fin_acked);
    struct net_dhcp_offer lease = {.yiaddr=0x0a25000f, .subnet_mask=0xffffff00,
        .router_ip=0x0a250002, .dns_ip=0x0a250003, .server_ip=0x0a250002, .lease_seconds=10};
    net_apply_dhcp_offer(&lease);
    struct reliefos_net_config config;
    now_ms += 3000;
    net_get_config(&config);
    assert(config.lease_seconds == 7 && config.dns_ip == lease.dns_ip);
    now_ms += 7000;
    net_get_config(&config);
    assert(!config.local_ip && !config.dns_ip && config.source == RELIEFOS_NET_CONFIG_SOURCE_NONE);
    now_ms += NET_SOCKET_CLOSE_HOLD_MS + 1;
    net_socket_gc();
    assert(buffers == 0);
    allocation_failure = 1;
    assert(net_socket_alloc(NULL, 7, 1000, true) == NULL && buffers == 0);
    allocation_failure = 0;
    s = net_socket_alloc(NULL, 7, 1000, true);
    assert(s && buffers == 3);
    net_socket_clear(s);
    assert(buffers == 0);
    net_config = (struct reliefos_net_config){.local_ip=0x0a25000f,.subnet_mask=0xffffff00,.gateway_ip=0x0a250002};
    test_tcp_listener_restart_releases_binding();
    test_tcp_ipv6_receive_options();
    test_tcp_ipv4_options();
    test_tcp_ipv6_window_scale();
    test_tcp_route_gateway_change();
    test_tcp_window_scale_options();
    test_tcp_bound_device_local_delivery();
    test_tcp_matching_and_scope_isolation();
    test_tcp_nodelay();
    test_nonblocking_tcp_send_without_ack();
    test_tcp_peer_window_and_persist();
    test_tcp_timeouts_and_read_errors();
    test_negative_socket_timeout_seconds_clamp_to_immediate();
    test_socket_registry_growth_and_legacy_snapshot();
    test_tcp_release_then_owner_exit_drains_queued_bytes();
    test_tcp_fin_retransmit_ack_and_half_close();
    test_tcp_peer_half_close_allows_reply();
    test_tcp_unacknowledged_fin_is_not_reclaimed();
    test_tcp_out_of_window_segment_cannot_ack_data();
    test_tcp_creating_network();
    test_tcp_loopback_queue_lifetime();
    test_tcp_legacy_scoped_connect();
    test_tcp_namespace_failures_and_owner();
    puts("[tcp-state] PASS socket lifetime, queued TCP, congestion/window flow, retransmit and partial ACK");
    return 0;
}

/* Real counted UNIX address parsing runs in this fixture. Only filesystem
 * endpoint resolution is outside its scope and must abort if ever reached;
 * actual inode/DAC/bind cases live in mount_backend_test and the native probe. */
int syscall_unix_path(struct vfs_namespace *ns,struct task *task,const char *name,
                          bool create,struct vfs_path *out)
{ (void)ns;(void)task;(void)name;(void)create;(void)out;abort(); }

uint32_t netdev_next(uint32_t after) { return after < 2 ? 2 : 0; }
int netdev_is_ready(uint32_t index) { return index == 2; }
const uint8_t *netdev_mac(uint32_t index) { (void)index; return e1000_mac(); }
void netdev_get_info(uint32_t index, struct e1000_info *out)
{ if (index == 2) e1000_get_info(out); else *out = (struct e1000_info){0}; }
int netdev_send(uint32_t index, const void *data, uint32_t length)
{ (void)index; return e1000_send(data, length); }
int netdev_poll(uint32_t index, void *frame, uint32_t capacity, uint32_t *length)
{ (void)index; return e1000_poll(frame, capacity, length); }
void netdev_counters(uint32_t index, struct net_proc_counters *out)
{ (void)index; *out = (struct net_proc_counters){0}; }
void net_ipv6_input_on(struct net_namespace *ns, uint32_t index, const uint8_t *frame, uint32_t length)
{ (void)ns; (void)index; net_ipv6_input(frame,length); }
void net_packet_input_on(struct net_namespace *ns, uint32_t index, const void *frame, uint32_t length)
{ assert(!ns); (void)index; net_packet_input(frame,length); }
int net_ipv6_link_changed_on(struct net_namespace *ns, uint32_t index, bool up) { (void)ns; (void)index; (void)up; return 0; }
void net_ipv6_detached_on(struct net_namespace *ns, uint32_t index) { (void)ns; (void)index; }
void netlink_ipv6_changed(struct net_namespace *ns) { (void)ns; }
void netlink_network_changed(struct net_namespace *ns) { (void)ns; }
void net_ipv6_nexthop_changed(struct net_namespace *ns, uint32_t id,
                              const struct net_nexthop *value)
{ (void)ns; (void)id; (void)value; }
void netlink_nexthop_changed(struct net_namespace *ns, const struct net_nexthop *value, bool deleted)
{ (void)ns; (void)value; (void)deleted; }
void net_udp_error_input(struct net_namespace *ns, uint32_t index,
                          const uint8_t *packet, uint32_t length,
                          const struct sock_extended_err *error,
                          const struct sockaddr_storage *offender)
{ (void)ns; (void)index; (void)packet; (void)length; (void)error; (void)offender; abort(); }

void net_udp_device_detached(struct net_namespace *ns, uint32_t index)
{ assert(!ns); (void)index; }
void net_packet_device_detached(uint32_t index) { (void)index; }
