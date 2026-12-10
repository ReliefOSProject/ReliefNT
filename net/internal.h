#ifndef RELIEFNT_NET_NET_C_INTERNAL_H
#define RELIEFNT_NET_NET_C_INTERNAL_H

/*
 * ReliefOS kernel networking: provides the network and socket service layer.
 * Handles interfaces, packet transport, TCP state, and user-facing requests.
 */
#include <reliefnt/console.h>
#include <reliefnt/e1000.h>
#include <reliefnt/heap.h>
#include <reliefnt/net.h>
#include <reliefnt/net_device.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_packet.h>
#include <reliefnt/net_udp.h>
#include <reliefnt/net_ipv6.h>
#include <linux/errno.h>
#include <linux/if.h>
#include <linux/in.h>
#include <linux/capability.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/sched.h>
#include <linux/poll.h>
#include <reliefnt/storage.h>
#include <reliefnt/time.h>
#include <reliefnt/wait.h>
#include <reliefos/layout.h>

#include <reliefos/device_abi.h>

#define ETH_TYPE_IPV4 0x0800u
#define ETH_TYPE_ARP 0x0806u
#define ARP_HTYPE_ETHERNET 0x0001u
#define ARP_OPER_REQUEST 0x0001u
#define ARP_OPER_REPLY 0x0002u
#define IPV4_PROTO_ICMP 1u
#define IPV4_PROTO_TCP 6u
#define IPV4_PROTO_UDP 17u
#define ICMP_ECHO_REPLY 0u
#define ICMP_ECHO_REQUEST 8u
#define TCP_FLAG_FIN 0x01u
#define TCP_FLAG_SYN 0x02u
#define TCP_FLAG_RST 0x04u
#define TCP_FLAG_PSH 0x08u
#define TCP_FLAG_ACK 0x10u
#define NET_FRAME_MAX 1536u
#define NET_ICMP_PAYLOAD_LEN 16u
#define NET_DHCP_PACKET_MAX 548u
#define NET_DHCP_PACKET_LEN 300u
#define NET_DNS_PACKET_MAX 512u
#define NET_NTP_PACKET_LEN 48u
#define NET_HTTP_REQUEST_MAX 640u
#define NET_DHCP_CLIENT_PORT 68u
#define NET_DHCP_SERVER_PORT 67u
#define NET_DNS_PORT 53u
#define NET_NTP_PORT 123u
#define NET_HTTP_PORT 80u
#define NET_DHCP_MAGIC 0x63825363u
#define NET_DHCP_DISCOVER 1u
#define NET_DHCP_OFFER 2u
#define NET_DHCP_REQUEST 3u
#define NET_DHCP_ACK 5u
#define NET_DHCP_NAK 6u
#define NET_BOOT_DHCP_ATTEMPTS 3u
#define NET_BOOT_DHCP_TIMEOUT_MS 4000u
#define NET_TCP_MSS 1460u
#define NET_TCP_WINDOW_SCALE_MAX 14u
#define NET_TCP_DEFAULT_WINDOW_SCALE 3u
#define NET_TCP_LISTEN 4u
#define NET_TCP_SYN_RECEIVED 5u
#define NET_TCP_SYN_RETRANSMIT_MS 500u
#define NET_TCP_INITIAL_RTO_MS 1000u
#define NET_TCP_MAX_RTO_MS 60000u
#define NET_TCP_MAX_RETRANSMITS 15u
#define NET_ARP_CACHE_SIZE 8u
#define NET_HTTP_DEFAULT_TIMEOUT_MS 8000u
#define NET_HTTP_MAX_TIMEOUT_MS 10000u
/* Scaling permits a 256 KiB socket window on low-latency LAN paths. */
#define NET_SOCKET_RX_CAP (256u * 1024u)
#define NET_SOCKET_TX_CAP (256u * 1024u)
#ifndef NET_TCP_TRACE
#define NET_TCP_TRACE 0
#endif
#define NET_SOCKET_CLOSE_HOLD_MS 10000u
#define NET_SOCKET_DEFAULT_TIMEOUT_MS 5000u
#define NET_NTP_UNIX_EPOCH_OFFSET 2208988800ULL

struct net_arp_wait {
    struct net_namespace *net_ns;
    uint32_t ifindex;
    uint32_t ip;
    uint8_t mac[6];
    uint32_t done;
};

struct net_ping_wait {
    uint32_t ifindex;
    uint32_t target_ip;
    uint16_t ident;
    uint16_t sequence;
    uint32_t done;
};

struct net_udp_wait {
    uint32_t ifindex;
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t dst_port;
    uint8_t *payload;
    uint32_t capacity;
    uint32_t length;
    uint32_t done;
};

struct net_tcp_wait {
    uint32_t ifindex;
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t remote_seq;
    uint32_t acked_seq;
    uint8_t *payload;
    uint32_t capacity;
    uint32_t length;
    uint32_t flags;
    uint32_t reset;
    uint32_t fin;
    uint32_t overflow;
    uint32_t changed;
};

struct net_dhcp_offer {
    uint32_t msg_type;
    uint32_t yiaddr;
    uint32_t subnet_mask;
    uint32_t router_ip;
    uint32_t dns_ip;
    uint32_t server_ip;
    uint32_t lease_seconds;
};

struct net_arp_cache_entry {
    uint32_t ifindex;
    uint32_t ip;
    uint8_t mac[6];
};

/**
 * @brief Stable TCP object registered until its owner and waiters are gone.
 *
 * The receive and transmit storage is allocated with this object. The network
 * registry never relocates sockets; collection detaches both embedded wait
 * queues and the optional active-work queue before releasing the creation
 * network reference and the object. Accepted children retain the listener's network.
 */
struct net_socket {
    struct net_namespace *net_ns;
    uint32_t used;
    bool fd_owned;
    bool owns_net_ns;
    bool shutdown_read;
    bool shutdown_write;
    int error;
    uint64_t syn_deadline;
    uint64_t syn_retransmit;
    int32_t handle;
    uint32_t owner_pid;
    uint32_t owner_uid;
    uint32_t state;
    uint32_t status;
    uint32_t local_ip;
    uint32_t remote_ip;
    uint32_t ifindex;
    uint32_t bound_ifindex;
    uint32_t next_hop;
    bool resolving_neighbor;
    struct in6_addr local6, remote6;
    uint32_t scope6, remote_scope6, mtu6;
    uint16_t peer_mss;
    uint8_t peer_window_scale;
    bool window_scale_negotiated;
    bool ipv6, mapped, v6only, bound, reuse, dont_fragment;
    bool nodelay;
    int unicast_hops, mtu_discover;
    int ipv4_ttl, ipv4_mtu_discover;
    bool ipv4_pktinfo, ipv4_recvttl;
    bool recv_pktinfo, recv_hoplimit;
    uint32_t backlog;
    struct net_socket *listener;
    uint16_t local_port;
    uint16_t remote_port;
    uint32_t local_seq;
    uint32_t remote_seq;
    uint32_t acked_seq;
    uint32_t peer_window;
    uint32_t peer_window_seq;
    uint32_t peer_window_ack;
    uint32_t tx_cwnd;
    uint32_t tx_ssthresh;
    uint32_t tx_rto_ms;
    uint32_t tx_retries;
    uint64_t tx_persist_deadline;
    bool peer_window_valid;
    bool tx_persist_probe;
    uint32_t rx_len;
    uint32_t rx_head;
    uint32_t rx_window_ack;
    uint32_t rx_window;
    bool rx_window_valid;
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    uint32_t created_ms;
    uint32_t changed_ms;
    /* These flags disambiguate legacy TIME_WAIT for read/write half-close. */
    uint32_t fin_received;
    bool fin_pending;
    bool fin_sent;
    bool fin_acked;
    uint8_t dst_mac[6];
    uint8_t *rx;
    uint8_t *tx;
    uint32_t tx_head;
    uint32_t tx_len;
    uint32_t tx_sent;
    uint64_t tx_retransmit_deadline;
    uint64_t receive_timeout;
    uint64_t send_timeout;
    struct kernel_wait_queue wait_read;
    struct kernel_wait_queue wait_write;
    struct net_socket *registry_next;
    struct net_socket *maintenance_next;
    struct net_socket *maintenance_prev;
    bool maintenance_queued;
};







































































































/* Remaining space already advertised to the peer, across sequence wrap. */




















































































































/* The descriptor table owns one reference per open file description. PID
 * filtering belongs to the management API, not inherited Linux descriptors. */


extern const uint8_t net_broadcast_mac[6];
extern uint32_t net_sequence;
extern uint16_t net_ipv4_id;
#define net_config (*net_interface_legacy_config())
#define net_interface_up (*net_interface_legacy_up())
extern struct net_socket *net_sockets;

/**
 * Net cpu relax.
 */
void net_cpu_relax(void);

/**
 * Net memcpy.
 * @param dst Value supplied by the caller.
 * @param src Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 */
void net_memcpy(void *dst, const void *src, uint32_t len);

/**
 * Net memzero.
 * @param dst Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 */
void net_memzero(void *dst, uint32_t len);

/**
 * Net strlen.
 * @param text NUL-terminated text supplied by the caller.
 * @param cap Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
uint32_t net_strlen(const char *text, uint32_t cap);

/**
 * Net mac is zero.
 * @param mac Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_mac_is_zero(const uint8_t mac[6]);

/**
 * Net memeq.
 * @param a Value supplied by the caller.
 * @param b Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
int net_memeq(const uint8_t *a, const uint8_t *b, uint32_t len);

/**
 * Net text eq len.
 * @param a Value supplied by the caller.
 * @param b Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
int net_text_eq_len(const char *a, const char *b, uint32_t len);

/**
 * Net get u16.
 * @param p Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
uint16_t net_get_u16(const uint8_t *p);

/**
 * Net get u32.
 * @param p Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
uint32_t net_get_u32(const uint8_t *p);

/**
 * Net put u16.
 * @param p Value supplied by the caller.
 * @param value Value supplied by the caller.
 */
void net_put_u16(uint8_t *p, uint16_t value);

/**
 * Net put u32.
 * @param p Value supplied by the caller.
 * @param value Value supplied by the caller.
 */
void net_put_u32(uint8_t *p, uint32_t value);

/**
 * Net tcp seq after or equal.
 * @param a Value supplied by the caller.
 * @param b Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_tcp_seq_after_or_equal(uint32_t a, uint32_t b);

/**
 * Net checksum.
 * @param data Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
uint16_t net_checksum(const uint8_t *data, uint32_t len);

/**
 * Net checksum partial.
 * @param sum Value supplied by the caller.
 * @param data Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
uint32_t net_checksum_partial(uint32_t sum, const uint8_t *data,
                                     uint32_t len);

/**
 * Net checksum finish.
 * @param sum Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
uint16_t net_checksum_finish(uint32_t sum);

/**
 * Net tcp checksum.
 * @param src_ip Value supplied by the caller.
 * @param dst_ip Value supplied by the caller.
 * @param tcp Value supplied by the caller.
 * @param tcp_len Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
uint16_t net_tcp_checksum(uint32_t src_ip, uint32_t dst_ip,
                                 const uint8_t *tcp, uint16_t tcp_len);

/**
 * Net append char.
 * @param dst Value supplied by the caller.
 * @param pos Output storage updated by the function.
 * @param cap Maximum number of elements available in the related buffer.
 * @param ch Value supplied by the caller.
 */
void net_append_char(char *dst, uint32_t *pos, uint32_t cap, char ch);

/**
 * Net append text.
 * @param dst Value supplied by the caller.
 * @param pos Output storage updated by the function.
 * @param cap Maximum number of elements available in the related buffer.
 * @param text NUL-terminated text supplied by the caller.
 */
void net_append_text(char *dst, uint32_t *pos, uint32_t cap,
                            const char *text);

/**
 * Net append u32.
 * @param dst Value supplied by the caller.
 * @param pos Output storage updated by the function.
 * @param cap Maximum number of elements available in the related buffer.
 * @param value Value supplied by the caller.
 */
void net_append_u32(char *dst, uint32_t *pos, uint32_t cap,
                           uint32_t value);

/**
 * Net timeout expired.
 * @param start_ms Value supplied by the caller.
 * @param timeout_ms Value supplied by the caller.
 * @param spins Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_timeout_expired(uint64_t start_ms, uint32_t timeout_ms,
                               uint32_t spins);

/**
 * Net arp cache clear.
 */
void net_arp_cache_clear(void);

/**
 * Net update config flags.
 */
void net_update_config_flags(void);

/**
 * Net set static fallback.
 */
void net_set_static_fallback(void);

/**
 * Net apply dhcp offer.
 * @param offer Value supplied by the caller.
 */
void net_apply_dhcp_offer(const struct net_dhcp_offer *offer);

/**
 * Net write eth.
 * @param frame Value supplied by the caller.
 * @param dst_mac Value supplied by the caller.
 * @param type Value supplied by the caller.
 */
void net_write_eth(uint8_t *frame, const uint8_t *dst_mac,
                          uint16_t type);

/**
 * Net route arp ip.
 * @param target_ip Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
uint32_t net_route_arp_ip(uint32_t target_ip);

/**
 * Net frame for us.
 * @param frame Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_frame_for_us(const uint8_t *frame);

/**
 * Net send udp to mac.
 * @param dst_mac Value supplied by the caller.
 * @param src_ip Value supplied by the caller.
 * @param dst_ip Value supplied by the caller.
 * @param src_port Value supplied by the caller.
 * @param dst_port Value supplied by the caller.
 * @param payload Value supplied by the caller.
 * @param payload_len Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_send_udp_to_mac(const uint8_t *dst_mac, uint32_t src_ip,
                               uint32_t dst_ip, uint16_t src_port,
                               uint16_t dst_port, const uint8_t *payload,
                               uint32_t payload_len);

/**
 * @brief Compute the still-unconsumed portion of the local advertised TCP window.
 * @param socket Stable receiving socket.
 * @return Remaining advertised bytes, clamped to zero.
 */
uint32_t net_socket_receive_window(const struct net_socket *socket);

/**
 * @brief Select an advertised receive window without retracting the offered right edge.
 * @param socket Stable receiving socket.
 * @return Window bytes bounded by local receive-ring capacity.
 */
uint32_t net_socket_select_window(const struct net_socket *socket);
/** @brief Send a TCP segment through the socket's selected IPv4 or IPv6 route.
 * @param socket Registered endpoint. @param seq Sequence. @param ack Acknowledgment.
 * @param flags TCP flags. @param payload Optional bytes. @param length Payload size.
 * @return Accepted byte count or negative errno. */
int net_send_tcp_socket(struct net_socket *socket, uint32_t seq, uint32_t ack,
                        uint8_t flags, const uint8_t *payload, uint32_t length);
/** @brief Check for deferred IPv4 loopback TCP segments.
 * @return True when the task-context network pump must deliver a segment. */
bool net_tcp_loop_pending(void);
/** @brief Deliver a bounded number of queued IPv4 loopback segments under execution ownership. */
void net_tcp_loop_service(void);
/** @brief Calculate the current safe TCP payload limit including peer MSS and IPv6 PMTU.
 * @param socket Registered endpoint. @return Positive payload byte limit. */
uint32_t net_socket_mss(const struct net_socket *socket);
/** @brief Create an IPv6 passive child after a validated initial SYN.
 * @param listener Registered listening endpoint. @param source Peer address.
 * @param destination Local address. @param source_port Peer port. @param ifindex Interface.
 * @param seq Peer initial sequence. @param window Peer window. @param mss Peer MSS or zero.
 * @return Child on successful SYN/ACK submission, otherwise null. */
struct net_socket *net_tcp_passive6(struct net_socket *listener,const struct in6_addr *source,
                                    const struct in6_addr *destination,uint16_t source_port,
                                    uint32_t ifindex,uint32_t seq,uint16_t window,uint16_t mss,
                                    uint8_t peer_window_scale,bool peer_window_scale_present);
/** @brief Create an IPv4 or mapped passive child without resolving ARP in receive context.
 * @param listener Listening endpoint. @param source Peer IPv4. @param destination Local IPv4.
 * @param source_port Peer port. @param source_mac Received next-hop Ethernet address.
 * @param seq Peer sequence. @param window Peer window. @param mss Peer MSS or zero.
 * @return Child on success, otherwise null. */
struct net_socket *net_tcp_passive4(struct net_socket *listener,uint32_t source,uint32_t destination,
                                    uint16_t source_port,const uint8_t *source_mac,
                                    uint32_t seq,uint16_t window,uint16_t mss);

/**
 * @brief Build and send one TCP segment with the socket's selected receive window.
 * @param dst_mac Ethernet destination address.
 * @param src_ip Host-order local IPv4 source address.
 * @param dst_ip Host-order peer IPv4 destination address.
 * @param src_port Local TCP port.
 * @param dst_port Peer TCP port.
 * @param seq TCP sequence number.
 * @param ack TCP acknowledgment number.
 * @param flags TCP control flags.
 * @param payload Segment payload, or null for an empty segment.
 * @param payload_len Payload byte count.
 * @return Driver result, or a negative transmit error.
 */
int net_send_tcp_to_mac(const uint8_t *dst_mac, uint32_t src_ip,
                               uint32_t dst_ip, uint16_t src_port,
                               uint16_t dst_port, uint32_t seq,
                               uint32_t ack, uint8_t flags,
                               const uint8_t *payload,
                               uint32_t payload_len);

/**
 * Net handle arp.
 * @param frame Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @param arp_wait Value supplied by the caller.
 */
void net_handle_arp(const uint8_t *frame, uint32_t len,
                           struct net_arp_wait *arp_wait);

/**
 * Net handle udp.
 * @param ip Value supplied by the caller.
 * @param total_len Value supplied by the caller.
 * @param ihl Value supplied by the caller.
 * @param src_ip Value supplied by the caller.
 * @param udp_wait Value supplied by the caller.
 */
void net_handle_udp(const uint8_t *ip, uint32_t total_len,
                           uint32_t ihl, uint32_t src_ip,
                           struct net_udp_wait *udp_wait);

/**
 * Net handle tcp.
 * @param ip Value supplied by the caller.
 * @param total_len Value supplied by the caller.
 * @param ihl Value supplied by the caller.
 * @param src_ip Value supplied by the caller.
 * @param source_mac Borrowed Ethernet source/next-hop MAC, nullable for loopback.
 * @param tcp_wait Value supplied by the caller.
 */
void net_handle_tcp(const uint8_t *ip, uint32_t total_len,
                           uint32_t ihl, uint32_t src_ip,
                           const uint8_t *source_mac,
                           struct net_tcp_wait *tcp_wait);

/**
 * Net handle ipv4.
 * @param frame Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @param ping_wait Value supplied by the caller.
 * @param udp_wait Value supplied by the caller.
 * @param tcp_wait Value supplied by the caller.
 */
void net_handle_ipv4(const uint8_t *frame, uint32_t len,
                            struct net_ping_wait *ping_wait,
                            struct net_udp_wait *udp_wait,
                            struct net_tcp_wait *tcp_wait);

/**
 * @brief Receive one NIC frame and service a bounded batch of queued TCP work.
 * @param arp_wait Optional synchronous ARP waiter.
 * @param ping_wait Optional synchronous ping waiter.
 * @param udp_wait Optional synchronous UDP waiter.
 * @param tcp_wait Optional synchronous TCP waiter.
 * @note Up to four active sockets progress even when the poll pass receives no
 *       frame; inactive registry entries are not scanned.
 */
void net_poll_once(struct net_arp_wait *arp_wait,
                          struct net_ping_wait *ping_wait,
                          struct net_udp_wait *udp_wait,
                          struct net_tcp_wait *tcp_wait);

/**
 * Net resolve mac.
 * @param ip Value supplied by the caller.
 * @param timeout_ms Value supplied by the caller.
 * @param out_mac Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_resolve_mac(uint32_t ip, uint32_t timeout_ms, uint8_t *out_mac);

/**
 * @brief Refresh the last-change timestamp used by diagnostics and collection.
 * @param socket Registered socket whose timestamp should be refreshed.
 */
void net_socket_touch(struct net_socket *socket);

/**
 * @brief Close a registered socket and wake readers, writers, and poll waiters.
 * @param socket Stable registered socket object.
 * @param status Final network status retained for diagnostics.
 * @note Call while socket lifetime is pinned; the object is not freed here.
 */
void net_socket_mark_closed(struct net_socket *socket, uint32_t status);
/** @brief Publish readiness for one TCP socket and ordinary poll/select users. */
void net_socket_readiness_notify(struct net_socket *socket, uint32_t events);

/**
 * @brief Apply a validated cumulative ACK to queued TCP data or a FIN.
 * @param socket Socket whose sequence space is acknowledged.
 * @param ack Next byte expected by the peer.
 * @note A FIN ACK advances sequence state without consuming transmit-ring bytes.
 */
void net_socket_acknowledge(struct net_socket *socket, uint32_t ack);

/**
 * @brief Retry active TCP handshakes, queued data, RTOs, persist probes, and FINs.
 * @return True if new sequence space or loopback was serviced, or the batch
 * did not reach every active socket. One turn services at most four sockets.
 */
bool net_tcp_service_sockets(void);

/**
 * @brief Check the active TCP work queue without scanning the socket registry.
 * @return True when queued data, a handshake, retransmission, persist probe, or FIN needs service.
 */
bool net_tcp_maintenance_pending(void);

/**
 * Net socket trace tls.
 * @param socket Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_socket_trace_tls(const struct net_socket *socket);

/**
 * Net ensure ipv4 config.
 * @param timeout_ms Value supplied by the caller.
 * @param require_dns Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
uint32_t net_ensure_ipv4_config(uint32_t timeout_ms, int require_dns);

/**
 * Net init.
 */
void net_init(void);

/**
 * Net is ready.
 * @return The value or status produced by the operation.
 */
int net_is_ready(void);

/**
 * @brief Send raw IPv4 using the configured route and Ethernet transport.
 * @param destination Host-order destination IPv4 address.
 * @param source Host-order bound source, zero selects the interface address.
 * @param protocol IPv4 protocol used when constructing a header.
 * @param header_included True when data already contains an IPv4 header.
 * @param data Borrowed validated message payload under the execution lock.
 * @param length Payload bytes.
 * @return Bytes accepted or negative errno; no fragmentation is implemented.
 */
int net_ipv4_send_raw(uint32_t destination, uint32_t source, uint8_t protocol,
                      bool header_included, const void *data, uint32_t length);

int net_ipv4_send_udp(uint32_t source, uint32_t destination, uint16_t source_port,
                       uint16_t destination_port, const void *data, uint32_t length);

/**
 * Net get config.
 * @param config Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_get_config(struct reliefos_net_config *config);

/**
 * Net set dns policy.
 * @param request Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_set_dns_policy(struct reliefos_net_dns_policy *request);

/**
 * Net dhcp renew.
 * @param request Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_dhcp_renew(struct reliefos_net_dhcp *request);

/**
 * Net ping.
 * @param request Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_ping(struct reliefos_net_ping *request);

/**
 * Net dns resolve.
 * @param request Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_dns_resolve(struct reliefos_net_dns *request);

/**
 * Net ntp sync.
 * @param request Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_ntp_sync(struct reliefos_time_sync *request);

/**
 * Net parse ipv4 literal.
 * @param text NUL-terminated text supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @param out_ip Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_parse_ipv4_literal(const char *text, uint32_t len,
                                  uint32_t *out_ip);

/**
 * Net http resolve hosts.
 * @param host Value supplied by the caller.
 * @param host_len Value supplied by the caller.
 * @param timeout_ms Value supplied by the caller.
 * @param out_ips Value supplied by the caller.
 * @param out_count Value supplied by the caller.
 * @param out_status Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_http_resolve_hosts(const char *host, uint32_t host_len,
                                  uint32_t timeout_ms, uint32_t *out_ips,
                                  uint32_t *out_count,
                                  uint32_t *out_status);

/**
 * @brief Register a dynamically backed TCP socket retaining the caller's network.
 * @param request Requested domain/type/protocol and output handle/status.
 * @param owner_pid Owning process identifier.
 * @param owner_uid Owning user identifier.
 * @return Zero when processed; request->status reports unsupported type or allocation failure.
 */
int net_socket_open(struct reliefos_net_socket_open *request, uint32_t owner_pid,
                    uint32_t owner_uid);

/**
 * @brief Resolve and connect a TCP socket, publishing selected endpoints.
 * @param request Socket handle, hostname/port, timeout, and output fields.
 * @param owner_pid Required owner process identifier.
 * @return Zero when processed; request->status carries connection outcome.
 */
int net_socket_connect(struct reliefos_net_socket_connect *request,
                       uint32_t owner_pid);

/**
 * @brief Queue bytes in the bounded TCP transmit ring without waiting for ACKs.
 * @param request Socket handle, borrowed payload, requested length, and result fields.
 * @param owner_pid Optional owner process filter.
 * @return Zero when processed; request reports bytes accepted and socket status.
 * @note Accepted bytes remain owned by the stable socket until ACKed.
 */
int net_socket_send(struct reliefos_net_socket_io *request, uint32_t owner_pid);

/**
 * @brief Read available TCP stream bytes or report EOF/status.
 * @param request Socket handle, writable buffer, requested length, and result fields.
 * @param owner_pid Optional owner process filter.
 * @return Zero when processed; request reports bytes returned and socket status.
 */
int net_socket_recv(struct reliefos_net_socket_io *request, uint32_t owner_pid);

/**
 * @brief Queue close work and a deferred FIN for an established TCP socket.
 * @param request Socket handle and output status.
 * @param owner_pid Optional owner process filter.
 * @return Zero when processed; request->status reports invalid handles.
 * @note The network pump drains accepted data before transmitting the FIN.
 */
int net_socket_close(struct reliefos_net_socket_close *request,
                     uint32_t owner_pid);

/**
 * @brief Count visible live TCP sockets and fill a bounded legacy snapshot.
 * @param request Snapshot capacity, optional entries, and live-count output.
 * @param viewer Task identity used to apply visibility rules.
 * @return Zero or a negative error for an invalid request.
 * @note request->count may exceed the fixed UAPI entry-array capacity.
 */
int net_connections(struct reliefos_net_connection_list *request,
                    const struct task *viewer);

/**
 * @brief Report readiness for an AF_INET socket to poll/select/epoll.
 * @param handle Internal socket handle.
 * @param owner_pid Optional process owner filter; zero accepts any owner.
 * @param events Requested poll bits.
 * @return Ready event bits or POLLNVAL for an unknown handle.
 */
short net_socket_poll_fd(int32_t handle, uint32_t owner_pid, short events);

/**
 * @brief Retain a socket for one installed AF_INET file description.
 * @param handle Internal socket handle.
 */
void net_socket_pin_fd(int32_t handle);

/**
 * @brief Close a socket description and immediately free an unbound closed endpoint.
 * @param handle Internal socket handle.
 * Bound or protocol-active endpoints retain their network until normal collection.
 */
void net_socket_release_fd(int32_t handle);

/**
 * @brief Park a blocking writer until the socket gains transmit queue space.
 * @param handle Internal socket handle.
 * @return One while parked, zero when it should retry, or a negative errno.
 * @note The caller retains the syscall file pin across retries; SO_SNDTIMEO is
 * applied in scheduler ticks, with UINT64_MAX representing an infinite wait.
 */
int net_socket_wait_writable(int32_t handle);

/**
 * @brief Park a blocking reader until its socket has data, EOF, or an error.
 * @param handle Internal socket handle.
 * @return One while parked, zero when it should retry, or a negative errno.
 * @note The caller retains the syscall file pin across retries; SO_RCVTIMEO is
 * applied in scheduler ticks, with UINT64_MAX representing an infinite wait.
 */
int net_socket_wait_readable(int32_t handle);

int net_socket_error(int32_t handle, bool clear);

int net_socket_available(int32_t handle);

int net_socket_connect_fd(int32_t handle, uint32_t ip, uint16_t port, bool nonblock);

int net_socket_shutdown_fd(int32_t handle, int how);

int net_socket_address(int32_t handle, uint32_t owner_pid,
                       uint32_t *local_ip, uint16_t *local_port,
                       uint32_t *remote_ip, uint16_t *remote_port);

/**
 * @brief Retire TCP sockets owned by a process that no longer has descriptors.
 * @param owner_pid Process identifier whose unowned network state is retired.
 * @note Pending accepted data and initiated FINs remain registered for pump
 *       progress; idle unconnected sockets are closed immediately.
 */
void net_close_owner_sockets(uint32_t owner_pid);

/**
 * Net driver detached.
 */
void net_driver_detached(void);

/**
 * Net http get.
 * @param request Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
int net_http_get(struct reliefos_net_http_get *request);

/**
 * Net device info.
 * @param flags Identifier or flags controlling the operation.
 * @param mac_value Value supplied by the caller.
 * @param local_ip Value supplied by the caller.
 */
void net_device_info(uint32_t *flags, uint64_t *mac_value, uint32_t *local_ip);

/** @copydoc net_interface_ioctl */
int net_interface_ioctl(struct net_namespace *ns, uint32_t request, uint64_t address);

/** @brief Report the real administrative and hardware state of eth0. */
bool net_interface_ready(void);


/** @brief Clear only one interface's ARP entries; zero clears every entry.
 * @param ifindex Stable interface index or zero. No driver callback or wait. */
void net_arp_cache_clear_on(uint32_t ifindex);
/** @brief Resolve an IPv4 neighbor on one specific Ethernet link.
 * @param ifindex Egress link. @param ip Next-hop IPv4, host order.
 * @param timeout_ms Bounded wait. @param out_mac Six writable bytes.
 * @return Zero or negative errno/legacy timeout status. */
int net_resolve_mac_on(struct net_namespace *ns, uint32_t ifindex, uint32_t ip, uint32_t timeout_ms, uint8_t out_mac[6]);
/** @brief Construct the link header with the selected device's source MAC.
 * @param ifindex Egress link. @param frame Fourteen writable bytes.
 * @param dst_mac Six destination bytes. @param type Host-order EtherType. */
void net_write_eth_on(struct net_namespace *ns, uint32_t ifindex, uint8_t *frame, const uint8_t *dst_mac, uint16_t type);
/** @brief Match the frame destination against a specific link and multicast policy.
 * @param ifindex Ingress link. @param frame Fourteen readable bytes.
 * @return Nonzero for an accepted link-layer destination. */
int net_frame_for_us_on(struct net_namespace *ns, uint32_t ifindex, const uint8_t *frame);
/** @brief Validate and process ARP while preserving ingress link identity.
 * @param ifindex Ingress link. @param frame Borrowed Ethernet frame.
 * @param len Frame bytes. @param wait Optional matching synchronous waiter. */
void net_handle_arp_on(struct net_namespace *ns, uint32_t ifindex, const uint8_t *frame, uint32_t len, struct net_arp_wait *wait);
/** @brief Validate and dispatch IPv4 using the receiving interface.
 * @param ifindex Ingress link. @param frame Borrowed Ethernet frame. @param len Bytes.
 * @param ping Optional ICMP waiter. @param udp Optional UDP waiter. @param tcp Optional TCP waiter. */
void net_handle_ipv4_on(struct net_namespace *ns, uint32_t ifindex, const uint8_t *frame, uint32_t len,
                         struct net_ping_wait *ping, struct net_udp_wait *udp, struct net_tcp_wait *tcp);
/** @brief Deliver checked IPv4 UDP with the original ingress interface.
 * @param ifindex Ingress link. @param ip Packet. @param total_len IP bytes.
 * @param ihl Header bytes. @param src_ip Host-order source. @param wait Optional waiter. */
void net_handle_udp_on(struct net_namespace *ns, uint32_t ifindex, const uint8_t *ip, uint32_t total_len,
                        uint32_t ihl, uint32_t src_ip, struct net_udp_wait *wait);


/** @brief Process TCP with a stable ingress device identity.
 * @param ns Borrowed ingress network, NULL for the initial network.
 * @param ifindex Ingress. @param ip IP packet. @param total_len Bytes. @param ihl Header size.
 * @param src_ip Peer address. @param source_mac Peer MAC or NULL for loopback.
 * @param wait Optional synchronous waiter. */
void net_handle_tcp_on(struct net_namespace *ns, uint32_t ifindex, const uint8_t *ip, uint32_t total_len,
                        uint32_t ihl, uint32_t src_ip, const uint8_t *source_mac, struct net_tcp_wait *wait);
/** @brief Create an incoming IPv4 child associated with its ingress link.
 * @param ifindex Ingress. @param listener Parent. @param source Peer. @param destination Local.
 * @param source_port Peer port. @param source_mac Peer MAC. @param seq Sequence.
 * @param window Peer window. @param mss MSS. @return Child or NULL. */
struct net_socket *net_tcp_passive4_on(uint32_t ifindex, struct net_socket *listener,
    uint32_t source, uint32_t destination, uint16_t source_port, const uint8_t *source_mac,
    uint32_t seq, uint16_t window, uint16_t mss, uint8_t peer_window_scale,
    bool peer_window_scale_present);
/** @brief Build and send a UDP frame on an explicit link.
 * @param ifindex Egress. @param mac Peer MAC. @param source Local. @param destination Peer.
 * @param source_port Local port. @param destination_port Peer port. @param payload Bytes.
 * @param length Payload length. @return Driver result or negative errno. */
int net_send_udp_to_mac_on(uint32_t ifindex, const uint8_t *mac, uint32_t source,
    uint32_t destination, uint16_t source_port, uint16_t destination_port,
    const uint8_t *payload, uint32_t length);

/** @brief Query whether device-state allocation retries remain pending. @return Retry hint. */
bool net_device_registration_pending(void);
/** @brief Retry one failed interface registration under execution ownership. */
void net_device_retry_registration(void);

#endif
