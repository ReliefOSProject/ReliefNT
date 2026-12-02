#include "internal.h"
#include <reliefnt/net_ipv6.h>

#define NET_TCP_MAINTENANCE_POLL_BUDGET 4u

static uint64_t net_tcp_maintenance_last_tick;
static bool net_tcp_maintenance_tick_valid;

/**
 * Net process frame.
 * @param frame Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @param arp_wait Value supplied by the caller.
 * @param ping_wait Value supplied by the caller.
 * @param udp_wait Value supplied by the caller.
 * @param tcp_wait Value supplied by the caller.
 */
static void net_process_frame(uint32_t ifindex, const uint8_t *frame, uint32_t len,
                              struct net_arp_wait *arp_wait,
                              struct net_ping_wait *ping_wait,
                              struct net_udp_wait *udp_wait,
                              struct net_tcp_wait *tcp_wait);


/**
 * Net process frame.
 * @param frame Value supplied by the caller.
 * @param len Maximum number of elements available in the related buffer.
 * @param arp_wait Value supplied by the caller.
 * @param ping_wait Value supplied by the caller.
 * @param udp_wait Value supplied by the caller.
 * @param tcp_wait Value supplied by the caller.
 */
static void net_process_frame(uint32_t ifindex, const uint8_t *frame, uint32_t len,
                              struct net_arp_wait *arp_wait,
                              struct net_ping_wait *ping_wait,
                              struct net_udp_wait *udp_wait,
                              struct net_tcp_wait *tcp_wait)
{
    uint16_t type;
    if (len < 14 || !net_frame_for_us_on(ifindex, frame)) {
        return;
    }
    type = net_get_u16(frame + 12);
    if (type == ETH_TYPE_ARP) {
        net_handle_arp_on(ifindex, frame, len, arp_wait);
    } else if (type == ETH_TYPE_IPV4) {
        net_handle_ipv4_on(ifindex, frame, len, ping_wait, udp_wait, tcp_wait);
    } else if (type == 0x86dd) {
        net_ipv6_input_on(NULL, ifindex, frame, len);
    }
}

/**
 * @brief Receive one NIC frame, dispatch it, and service a bounded TCP work batch.
 * @param arp_wait Optional synchronous ARP waiter.
 * @param ping_wait Optional synchronous ping waiter.
 * @param udp_wait Optional synchronous UDP waiter.
 * @param tcp_wait Optional synchronous TCP waiter.
 * @note Up to four active sockets are serviced after receive dispatch even when
 *       no frame arrived; inactive registry entries are not scanned.
 */
void net_poll_once(struct net_arp_wait *arp_wait,
                          struct net_ping_wait *ping_wait,
                          struct net_udp_wait *udp_wait,
                          struct net_tcp_wait *tcp_wait)
{
    net_device_retry_registration();
    uint8_t frame[NET_FRAME_MAX];
    uint32_t len = 0;
    static uint32_t previous;
    uint32_t ifindex = netdev_next(previous);
    if (!ifindex) ifindex = netdev_next(0);
    previous = ifindex;
    if (ifindex && net_interface_is_up(NULL, ifindex)) {
        int ret = netdev_poll(ifindex, frame, sizeof(frame), &len);
        if (ret > 0 && len) {
            net_packet_input_on(NULL, ifindex, frame, len);
            net_process_frame(ifindex, frame, len, arp_wait, ping_wait, udp_wait, tcp_wait);
        }
    }
    net_tcp_service_sockets();
    net_ipv6_poll();
}

void net_poll_packets(void)
{
    for (unsigned i = 0; i < 32; ++i) net_poll_once(0, 0, 0, 0);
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
        while (used<budget && slice<8) {
            ++used; ++slice;
            uint32_t length=0;
            int result=netdev_poll_notified(id,frame,sizeof(frame),&length);
            more=result>0 || result==-90 || result==-74;
            if (result>0 && length && net_interface_is_up(NULL, id)) {
                net_packet_input_on(NULL,id,frame,length);
                net_process_frame(id,frame,length,NULL,NULL,NULL,NULL);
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
    return (net_device_registration_pending() || net_tcp_maintenance_pending() ||
            net_ipv6_maintenance_pending()) &&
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

    for (uint32_t i = 0; i < NET_TCP_MAINTENANCE_POLL_BUDGET &&
         (net_device_registration_pending() || net_tcp_maintenance_pending() || net_ipv6_maintenance_pending()); ++i) {
        net_poll_once(0, 0, 0, 0);
    }
}
