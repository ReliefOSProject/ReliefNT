/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../net/internal.h"
#include "../../net/utility.c"
#include "../../net/link/ethernet.c"
#include "../../net/link/arp.c"
#include "../../net/ipv4/udp.c"

const uint8_t net_broadcast_mac[6] = {255,255,255,255,255,255};
uint16_t net_ipv4_id;
static uint64_t clock_ms;
static bool ready[2] = {true,true};
static const uint8_t device_macs[2][6] = {{2,0,0,0,0,1},{2,0,0,0,0,2}};
static const uint8_t peer_macs[2][6] = {{2,1,0,0,0,1},{2,1,0,0,0,2}};
static struct net_interface devices[2] = {
    {.index=2,.up=true,.config={.local_ip=0x0a00020f,.subnet_mask=0xffffff00}},
    {.index=3,.up=true,.config={.local_ip=0x0a00030f,.subnet_mask=0xffffff00}}
};
static uint8_t wire[1514];
static uint32_t wire_length, wire_index, transmissions;

static uint32_t reference_checksum_partial(uint32_t sum, const uint8_t *data,
                                           uint32_t length)
{
    while (length > 1) {
        sum += net_get_u16(data);
        data += 2;
        length -= 2;
    }
    if (length)
        sum += (uint16_t)data[0] << 8;
    return sum;
}

static uint16_t reference_checksum_finish(uint32_t sum)
{
    while (sum >> 16)
        sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

static void test_checksum_blocks(void)
{
    static const uint32_t lengths[] = {
        0, 1, 2, 3, 7, 8, 9, 63, 64, 65, 1459, 1460, 1461, 4096,
        65534, 65535
    };
    static const uint32_t seeds[] = {0, 0x12345678u, 0xfedcba98u};
    uint8_t data[65543];
    for (uint32_t i = 0; i < sizeof(data); ++i)
        data[i] = (uint8_t)(i * 37u + 11u);

    for (uint32_t offset = 0; offset < 8; ++offset) {
        for (uint32_t length = 0; length <= 256; ++length) {
            uint32_t expected = reference_checksum_partial(0, data + offset,
                                                           length);
            assert(net_checksum(data + offset, length) ==
                   reference_checksum_finish(expected));
        }
        for (uint32_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
            uint32_t length = lengths[i];
            for (uint32_t j = 0; j < sizeof(seeds) / sizeof(seeds[0]); ++j) {
                uint32_t expected = reference_checksum_partial(seeds[j],
                    data + offset, length);
                assert(net_checksum_partial(seeds[j], data + offset, length) ==
                       expected);
                assert(net_checksum_finish(net_checksum_partial(seeds[j],
                    data + offset, length)) ==
                       reference_checksum_finish(expected));
            }
        }
    }
}

uint64_t time_uptime_ms(void) { return clock_ms; }
uint32_t netdev_next(uint32_t after) { return after < 2 ? 2 : after == 2 ? 3 : 0; }
const uint8_t *netdev_mac(uint32_t index) { assert(index==2 || index==3); return device_macs[index-2]; }
bool net_interface_is_ready(struct net_namespace *ns, uint32_t index) { return index>=2 && index<=3 && ready[index-2]; }
struct net_interface *net_interface_get(struct net_namespace *ns, uint32_t index) { return index>=2 && index<=3 ? &devices[index-2] : NULL; }
int net_interface_get_config(struct net_namespace *ns, uint32_t index, struct reliefos_net_config *out)
{
    struct net_interface *device=net_interface_get(NULL, index);
    if (!device) return -LINUX_ENODEV;
    *out=device->config;
    return 0;
}
bool net_interface_name(struct net_namespace *ns, uint32_t index, char out[16])
{ if (index<2 || index>3) return false; strcpy(out,index==2 ? "eth0" : "eth1"); return true; }
int netdev_send(uint32_t index, const void *frame, uint32_t length)
{
    assert(net_interface_is_ready(NULL, index) && length<=sizeof(wire));
    wire_index=index; wire_length=length; ++transmissions;
    memcpy(wire,frame,length);
    return 0;
}
int net_ipv4_route_lookup(struct net_namespace *ns, uint32_t destination, uint32_t source, uint32_t scope, struct net_ipv4_path *out)
{
    uint32_t index=scope ? scope : (destination & 0xffffff00)==0x0a000300 ? 3 : 2;
    if (!net_interface_is_ready(NULL, index)) return -LINUX_ENETDOWN;
    *out=(struct net_ipv4_path){.ifindex=index,.source=source ? source : devices[index-2].config.local_ip,
        .destination=destination,.next_hop=destination};
    return 0;
}
void net_poll_once(struct net_arp_wait *arp, struct net_ping_wait *ping,
                    struct net_udp_wait *udp, struct net_tcp_wait *tcp)
{ (void)arp; (void)ping; (void)udp; (void)tcp; ++clock_ms; }
void net_udp_input_ex(struct net_namespace *ns, uint32_t source, uint32_t destination, uint16_t source_port,
                       uint16_t destination_port, const void *data, uint32_t length, int index, uint8_t ttl)
{ (void)ns; (void)source; (void)destination; (void)source_port; (void)destination_port; (void)data; (void)length; (void)index; (void)ttl; }

static void neighbor(uint32_t index, uint32_t ip, const uint8_t mac[6], uint16_t operation)
{
    uint8_t frame[42]={0};
    net_write_eth_on(NULL, index,frame,device_macs[index-2],ETH_TYPE_ARP);
    net_put_u16(frame+14,ARP_HTYPE_ETHERNET); net_put_u16(frame+16,ETH_TYPE_IPV4);
    frame[18]=6; frame[19]=4; net_put_u16(frame+20,operation);
    memcpy(frame+22,mac,6); net_put_u32(frame+28,ip);
    net_put_u32(frame+38,devices[index-2].config.local_ip);
    net_handle_arp_on(NULL, index,frame,sizeof(frame),NULL);
}
int main(void)
{
    test_checksum_blocks();
    /* The same next-hop address is valid on two separate Ethernet links. */
    const uint32_t peer=0x0a000002;
    neighbor(2,peer,peer_macs[0],ARP_OPER_REPLY);
    neighbor(3,peer,peer_macs[1],ARP_OPER_REPLY);
    struct net_ipv4_neighbor snapshot[2];
    assert(net_ipv4_neighbors(NULL, NULL, 0) == 2);
    assert(net_ipv4_neighbors(NULL, snapshot, 1) == 2);
    assert(snapshot[0].ifindex == 2 && snapshot[0].address == peer);
    assert(!memcmp(snapshot[0].mac, peer_macs[0], 6));
    assert(net_ipv4_neighbors(NULL, snapshot, 2) == 2);
    assert(snapshot[1].ifindex == 3 && snapshot[1].address == peer);
    assert(!memcmp(snapshot[1].mac, peer_macs[1], 6));
    struct net_namespace other = {0};
    assert(!net_ipv4_neighbors(&other, snapshot, 2));
    uint8_t mac[6];
    assert(!net_resolve_mac_on(NULL, 2,peer,20,mac) && !memcmp(mac,peer_macs[0],6));
    assert(!net_resolve_mac_on(NULL, 3,peer,20,mac) && !memcmp(mac,peer_macs[1],6));
    assert(!transmissions);
    net_arp_cache_clear_on(2);
    assert(net_ipv4_neighbors(NULL, snapshot, 2) == 1 && snapshot[0].ifindex == 3);
    assert(!net_resolve_mac_on(NULL, 3,peer,20,mac) && !memcmp(mac,peer_macs[1],6));
    assert(!transmissions);
    neighbor(3,peer,peer_macs[1],ARP_OPER_REQUEST);
    assert(wire_index==3 && wire_length==42 && net_get_u16(wire+20)==ARP_OPER_REPLY);
    assert(!memcmp(wire+6,device_macs[1],6));
    assert(net_get_u32(wire+28)==devices[1].config.local_ip);
    neighbor(3,0x0a000302,peer_macs[1],ARP_OPER_REPLY);
    assert(!net_ipv4_send_udp_on(NULL,3,0,0x0a000302,55000,55001,"second",6));
    assert(wire_index==3 && wire_length==48 && !memcmp(wire,peer_macs[1],6));
    assert(!memcmp(wire+6,device_macs[1],6) && net_get_u32(wire+26)==devices[1].config.local_ip);
    assert(!net_ipv4_send_udp_options(NULL, 3, 0, 0x0a000302, 55000, 55001, "ttl", 3, 253, true));
    assert(wire[22] == 253 && net_get_u16(wire + 20) == 0x4000);
    assert(!net_checksum(wire + 14, 20));
    const uint8_t multicast_mac[6] = {1, 0, 0x5e, 0, 0, 0xfb};
    assert(!net_ipv4_send_udp_options(NULL, 3, 0, 0xe00000fb, 5353, 5353, "mdns", 4, 255, false));
    assert(wire_index == 3 && !memcmp(wire, multicast_mac, sizeof(multicast_mac)));
    assert(wire[22] == 255 && !net_get_u16(wire + 20) && !net_checksum(wire + 14, 20));
    assert(net_frame_for_us_on(NULL, 3, wire));
    wire[3] |= 0x80;
    assert(!net_frame_for_us_on(NULL, 3, wire));
    uint32_t before=transmissions;
    ready[0]=false;
    assert(net_resolve_mac_on(NULL, 2,peer,20,mac)==-LINUX_ENETDOWN);
    assert(!net_ipv4_send_udp_on(NULL,3,0,0x0a000302,55000,55001,"ok",2));
    assert(transmissions==before+1 && wire_index==3);
    puts("PASS per-interface ARP, UDP TTL/DF, multicast MAC/filter and independent link failure");
    return 0;
}

const uint8_t *net_interface_mac(struct net_namespace *ns, uint32_t index)
{ assert(!ns); return netdev_mac(index); }
int net_interface_transmit(struct net_namespace *ns, uint32_t index, const void *data, uint32_t length)
{ assert(!ns); return netdev_send(index, data, length); }

void *kernel_malloc(size_t size) { return malloc(size); }
