#include "internal.h"
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/net_wlan.h>

#define NET_TCP_MAINTENANCE_POLL_BUDGET 4u
#define NET_SYNC_POLL_BUDGET 32u
#define NET_RX_REPLY_MAX_POLLS 1024u
#define NET_RX_REPLY_MAX_US 180u
#define NET_RX_REPLY_TICK_US 2000u

static uint64_t net_tcp_maintenance_last_tick;
static bool net_tcp_maintenance_tick_valid;
static uint32_t net_poll_previous;
static uint64_t net_rx_reply_tick;
static uint32_t net_rx_reply_used_us;

/**
 * @brief Deliver an admitted Ethernet frame to packet sockets and the protocol stack.
 * @param ns Borrowed network namespace. @param ifindex Receiving interface.
 * @param frame Borrowed Ethernet bytes. @param len Readable frame length.
 * @param arp_wait Value supplied by the caller.
 * @param ping_wait Value supplied by the caller.
 * @param udp_wait Value supplied by the caller.
 * @param tcp_wait Value supplied by the caller.
 */
static void net_process_frame(struct net_namespace *ns, uint32_t ifindex, const uint8_t *frame, uint32_t len,
                              struct net_arp_wait *arp_wait,
                              struct net_ping_wait *ping_wait,
                              struct net_udp_wait *udp_wait,
                              struct net_tcp_wait *tcp_wait)
{
#ifdef CONFIG_WLAN
    struct net_interface *iface = net_interface_get(ns, ifindex);
    if (iface && !net_wlan_frame_allowed(iface->wlan, frame, len)) return;
#endif
    net_packet_input_on(ns, ifindex, frame, len);
    uint16_t type;
    if (len < 14 || !net_frame_for_us_on(ns, ifindex, frame)) {
        return;
    }
    type = net_get_u16(frame + 12);
    if (type == ETH_TYPE_ARP) {
        net_handle_arp_on(ns, ifindex, frame, len, arp_wait);
    } else if (type == ETH_TYPE_IPV4) {
        net_handle_ipv4_on(ns, ifindex, frame, len, ping_wait, udp_wait, tcp_wait);
    } else if (type == 0x86dd) {
        net_ipv6_input_on(ns, ifindex, frame, len);
    }
}

/** @brief Deliver one deferred veth frame under network execution ownership. */
static bool net_poll_veth(struct net_arp_wait *arp_wait)
{
    struct net_veth_frame *frame = net_veth_receive();
    if (!frame) return false;
    struct net_interface *iface = frame->receiver;
    struct net_namespace *ns = iface->net_ns;
    uint32_t index = iface->index;
    if ((!ns || __atomic_load_n(&ns->references, __ATOMIC_ACQUIRE)) &&
        net_interface_is_ready(ns, index)) {
        net_namespace_get(ns);
        ++iface->counters.rx_packets;
        iface->counters.rx_bytes += frame->length;
        net_process_frame(ns, index, frame->data, frame->length, arp_wait, NULL, NULL, NULL);
        net_namespace_put(ns);
    } else {
        ++iface->counters.rx_drops;
    }
    kernel_free(frame);
    return true;
}

/** @brief Find the next live NIC in circular order.
 * @param after Last visited interface, or zero at the start.
 * @return Next live interface or zero when the registry is empty.
 */
static uint32_t net_poll_next(uint32_t after)
{
    uint32_t next = netdev_next(after);
    return next || !after ? next : netdev_next(0);
}

/** @brief Test administrative readiness and, for a WLAN, association.
 * @param ifindex Live NIC index. @return True when its data may enter the stack.
 */
static bool net_can_receive(uint32_t ifindex)
{
    if (!net_interface_is_up(NULL, ifindex)) return false;
#ifdef CONFIG_WLAN
    struct net_interface *iface = net_interface_get(NULL, ifindex);
    if (iface && iface->wlan) return iface->wlan->association != 0;
#endif
    return true;
}

/** @brief Dispatch one polled descriptor and advance the shared NIC cursor.
 * @param ifindex Next interface, or zero when no NIC is available.
 * @param arp_wait Optional synchronous ARP waiter.
 * @param ping_wait Optional ICMP waiter.
 * @param udp_wait Optional synchronous UDP waiter.
 * @param tcp_wait Optional TCP waiter.
 * @return True if the provider consumed a descriptor, even if it dropped the frame.
 */
static bool net_poll_frame(uint32_t ifindex, struct net_arp_wait *arp_wait,
                           struct net_ping_wait *ping_wait, struct net_udp_wait *udp_wait,
                           struct net_tcp_wait *tcp_wait)
{
    net_poll_previous = ifindex;
    if (!ifindex || !net_can_receive(ifindex)) return false;
    uint8_t frame[NET_FRAME_MAX];
    uint32_t len = 0;
    int ret = netdev_poll(ifindex, frame, sizeof(frame), &len);
    if (ret > 0 && len) {
        net_process_frame(NULL, ifindex, frame, len, arp_wait, ping_wait, udp_wait, tcp_wait);
    }
    return ret > 0 || ret == -LINUX_EMSGSIZE || ret == -LINUX_EBADMSG;
}

/** @brief Run one NIC and protocol turn for optional synchronous waiters.
 * @param arp_wait Optional ARP waiter. @param ping_wait Optional ICMP waiter.
 * @param udp_wait Optional UDP waiter. @param tcp_wait Optional TCP waiter.
 */
void net_poll_once(struct net_arp_wait *arp_wait, struct net_ping_wait *ping_wait,
                   struct net_udp_wait *udp_wait, struct net_tcp_wait *tcp_wait)
{
    net_device_retry_registration();
    (void)net_poll_frame(net_poll_next(net_poll_previous), arp_wait, ping_wait, udp_wait, tcp_wait);
    (void)net_poll_veth(arp_wait);
    (void)net_tcp_service_sockets();
    (void)net_ipv6_poll();
}

/** @copydoc net_poll_packets */
void net_poll_packets(void)
{
    net_device_retry_registration();
    uint32_t first_idle = 0;
    uint32_t id = net_poll_next(net_poll_previous);
    for (unsigned turn = 0; turn < NET_SYNC_POLL_BUDGET; ++turn) {
        bool progressed = net_poll_frame(id, NULL, NULL, NULL, NULL);
        progressed |= net_poll_veth(NULL);
        progressed |= net_tcp_service_sockets();
        progressed |= net_ipv6_poll();
        if (progressed) first_idle = 0;
        else if (!id) break;
        else if (!first_idle) first_idle = id;
        id = net_poll_next(id);
        if (first_idle && id == first_idle) break;
    }
}

/** @copydoc net_poll_datagram_reply */
void net_poll_datagram_reply(uint32_t ifindex)
{
    if (!net_interface_is_up(NULL, ifindex) || !netdev_rx_is_polling(ifindex)) return;
    uint64_t tick = time_ticks();
    if (tick != net_rx_reply_tick) {
        net_rx_reply_tick = tick;
        net_rx_reply_used_us = 0;
    }
    uint32_t limit = NET_RX_REPLY_TICK_US - net_rx_reply_used_us;
    if (!limit) return;
    if (limit > NET_RX_REPLY_MAX_US) limit = NET_RX_REPLY_MAX_US;

    uint64_t start = time_work_counter_us();
    uint64_t elapsed;
    for (unsigned turn = 0; ; ++turn) {
        bool received = net_poll_frame(ifindex, NULL, NULL, NULL, NULL);
        elapsed = time_work_counter_us() - start;
        if (received || elapsed >= limit) break;
        if (turn + 1u == NET_RX_REPLY_MAX_POLLS) {
            /* Even before a sub-tick clock is available, cap time spent polling. */
            elapsed = limit;
            break;
        }
        __asm__ volatile("pause");
    }
    net_rx_reply_used_us += elapsed < limit ? (uint32_t)elapsed : limit;
}

/** @brief Drain notified NICs in fair slices with a strict descriptor budget.
 * @param budget Maximum receive attempts, including empty/dropped descriptors.
 * Task context under network execution ownership. Each slice admits ordinary
 * netdev_poll owner pins; no module callback/context is retained between turns.
 * A full slice requeues the NIC so only an observed empty queue completes it.
 * Administratively down links still drain/rearm control events, but their
 * packets never enter the protocol stack or AF_PACKET receive path.
 */
void net_poll_rx_budget(uint32_t budget)
{
    static uint32_t previous;
    uint8_t frame[NET_FRAME_MAX];
    uint32_t used=0;
    while (used<budget) {
        uint32_t id=netdev_rx_take(previous);
        if (!id) break;
        previous=id;
        unsigned slice=0;
        bool more=false;
        while (used<budget && slice<16) {
            ++used; ++slice;
            uint32_t length=0;
            int result=netdev_poll_notified(id,frame,sizeof(frame),&length);
            more=result>0 || result==-90 || result==-74;
            if (result>0 && length && net_can_receive(id)) {
                net_process_frame(NULL, id,frame,length,NULL,NULL,NULL,NULL);
            }
            if (!more) break;
        }
        if (more) netdev_rx_notify(id);
        net_tcp_service_sockets();
        net_ipv6_poll();
    }
}

/**
 * @brief Test whether TCP or IPv6 work is due for its next maintenance batch.
 * @return True when active work and the current tick permit a bounded poll pass.
 * @note Constant-time, requires kernel execution ownership, and never scans
 *       idle sockets.
 */
bool net_tcp_maintenance_due(void)
{
    bool station_pending = false;
#ifdef CONFIG_WLAN
    station_pending = net_wlan_present();
#endif
    return (net_device_registration_pending() || net_tcp_maintenance_pending() ||
            net_ipv6_maintenance_pending() || net_veth_pending() || station_pending) &&
        (!net_tcp_maintenance_tick_valid ||
         time_ticks() != net_tcp_maintenance_last_tick);
}

/**
 * @brief Run the bounded timer-paced TCP and IPv6 network maintenance pump.
 * @note Called from task-context scheduler boundaries with the kernel execution
 *       transaction held. A tick gate bounds NIC polling, including unsolicited
 *       IPv6 discovery traffic when no TCP socket has active work.
 */
void net_tcp_maintenance(void)
{
    if (!net_tcp_maintenance_due()) return;
    net_tcp_maintenance_tick_valid = true;
    net_tcp_maintenance_last_tick = time_ticks();

    bool station_pending = false;
#ifdef CONFIG_WLAN
    station_pending = net_wlan_present();
    if (station_pending) net_wlan_service();
#endif
    for (uint32_t i = 0; i < NET_TCP_MAINTENANCE_POLL_BUDGET &&
         (net_device_registration_pending() || net_tcp_maintenance_pending() ||
          net_ipv6_maintenance_pending() || net_veth_pending() || station_pending); ++i) {
        net_poll_once(0, 0, 0, 0);
    }
}
