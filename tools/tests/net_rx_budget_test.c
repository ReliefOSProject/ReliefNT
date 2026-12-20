/* SPDX-License-Identifier: Apache-2.0 */
/* Exercise the real receive dispatcher against finite NIC completion queues. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../net/internal.h"
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_wlan.h>

extern void net_poll_rx_budget(uint32_t) __attribute__((weak));
static unsigned frames[2], pending[2], delivered[2], attempts, timers;
static unsigned dropped;
static unsigned transmit_turns;
static unsigned arrive_after;
static uint64_t ticks, work_us;
static bool down;
static bool polling;
#ifdef CONFIG_WLAN
static struct net_wlan_station station = {.association = 1, .authorized = true};
static struct net_interface interfaces[2] = {{.wlan = &station}, {0}};
static unsigned port_checks;
static bool eapol;

/** @brief Return one live fixture NIC while preserving wired and wireless cases.
 * @param ns Root namespace. @param index Fixture NIC identity.
 * @return Borrowed interface or NULL for an unknown index.
 */
struct net_interface *net_interface_get(struct net_namespace *ns, uint32_t index)
{ assert(!ns); return index >= 2 && index <= 3 ? &interfaces[index - 2] : NULL; }

/** @brief Model the separately tested controlled port in the real RX dispatcher.
 * @param wlan Optional station. @param frame Borrowed Ethernet frame.
 * @param length Frame size. @return True for wired, authorized or EAPOL traffic.
 */
bool net_wlan_frame_allowed(const struct net_wlan_station *wlan, const void *frame, uint32_t length)
{
    ++port_checks;
    const uint8_t *ethernet = frame;
    assert(length == 64);
    return !wlan || (wlan->association &&
        (wlan->authorized || (ethernet[12] == 0x88 && ethernet[13] == 0x8e)));
}

/** @brief Keep protocol maintenance idle outside the explicit receive tests.
 * @return False because the fixture drives receive service directly.
 */
bool net_wlan_present(void) { return false; }

/** @brief Supply the wireless maintenance callback without additional work. */
void net_wlan_service(void) {}
#endif
uint32_t netdev_rx_take(uint32_t after)
{
    for (unsigned pass=0;pass<2;++pass) for (unsigned i=0;i<2;++i)
        if (pending[i] && (pass || i+2>after)) { pending[i]=0; return i+2; }
    return 0;
}
void netdev_rx_notify(uint32_t id) { assert(id>=2 && id<=3); pending[id-2]=1; }
bool netdev_rx_is_polling(uint32_t id) { return id==2 && polling; }
uint32_t netdev_next(uint32_t after) { return after<2 ? 2 : after==2 ? 3 : 0; }
bool net_interface_is_up(struct net_namespace *ns, uint32_t id) { (void)ns; return id>=2 && id<=3 && !down; }
int netdev_poll(uint32_t id,void *frame,uint32_t capacity,uint32_t *length)
{
    assert(id>=2 && id<=3 && capacity>=64); ++attempts; *length=0;
    if (id==2 && arrive_after && !--arrive_after) ++frames[0];
    if (!frames[id-2]) return 0;
    --frames[id-2];
    if (dropped) { --dropped; return -74; }
    memset(frame,0,64);
#ifdef CONFIG_WLAN
    if (eapol) { ((uint8_t *)frame)[12] = 0x88; ((uint8_t *)frame)[13] = 0x8e; }
#endif
    *length=64; return 1;
}
int netdev_poll_notified(uint32_t id,void *frame,uint32_t capacity,uint32_t *length)
{ return netdev_poll(id,frame,capacity,length); }
void net_packet_input_on(struct net_namespace *ns, uint32_t id,const void *frame,uint32_t length)
{ assert(!ns); assert(frame && length==64); ++delivered[id-2]; }
int net_frame_for_us_on(struct net_namespace *ns, uint32_t id,const uint8_t *frame) { assert(!ns); (void)id;(void)frame;return 0; }
uint16_t net_get_u16(const uint8_t *data) { return (uint16_t)data[0]<<8|data[1]; }
void net_handle_arp_on(struct net_namespace *ns, uint32_t id,const uint8_t *p,uint32_t n,struct net_arp_wait *w)
{ assert(!ns); (void)id;(void)p;(void)n;(void)w; }
void net_handle_ipv4_on(struct net_namespace *ns, uint32_t id,const uint8_t *p,uint32_t n,struct net_ping_wait *a,
    struct net_udp_wait *b,struct net_tcp_wait *c) { assert(!ns); (void)id;(void)p;(void)n;(void)a;(void)b;(void)c; }
void net_ipv6_input_on(struct net_namespace *ns, uint32_t id,const uint8_t *p,uint32_t n) { (void)ns; (void)id;(void)p;(void)n; }
bool net_tcp_service_sockets(void)
{
    ++timers;
    if (!transmit_turns) return false;
    --transmit_turns;
    return true;
}
bool net_ipv6_poll(void) { return false; }
void net_device_retry_registration(void) {}
bool net_device_registration_pending(void) { return false; }
bool net_tcp_maintenance_pending(void) { return false; }
bool net_ipv6_maintenance_pending(void) { return false; }
uint64_t time_ticks(void) { return ticks; }
uint64_t time_work_counter_us(void) { work_us+=10; return work_us; }
int main(void)
{
    if (!net_poll_rx_budget) { fputs("FAIL: budgeted IRQ receive service is unavailable\n",stderr); return 1; }
    frames[0]=frames[1]=100; pending[0]=pending[1]=1;
    net_poll_rx_budget(64);
    assert(attempts==64 && delivered[0]==32 && delivered[1]==32);
    assert(pending[0] && pending[1]);
    assert(timers && timers<=64);
    dropped=100; unsigned before=attempts;
    net_poll_rx_budget(32); assert(attempts-before==32);
    dropped=0; frames[0]=frames[1]=0;
    before=attempts; net_poll_rx_budget(32);
    assert(attempts-before==2 && !pending[0] && !pending[1]);
    before=attempts; net_poll_packets();
    if (attempts-before!=2) {
        fputs("FAIL: empty synchronous poll repeated already-drained NICs\n",stderr);
        return 1;
    }
    before=attempts; transmit_turns=5;
    net_poll_packets();
    assert(attempts-before==7 && transmit_turns==0);
    before=attempts; frames[0]=frames[1]=40;
    net_poll_packets();
    assert(attempts-before==32 && frames[0]==24 && frames[1]==24);
    frames[0]=frames[1]=0;
    before=attempts; net_poll_datagram_reply(2);
    assert(attempts==before); /* Notification-driven devices need no recheck. */
    polling=true; arrive_after=4;
    net_poll_datagram_reply(2);
    assert(attempts-before==4 && !frames[0]);
    for (unsigned i=0; i<16; ++i) net_poll_datagram_reply(2);
    before=attempts; net_poll_datagram_reply(2);
    assert(attempts==before); /* Empty polls exhaust the shared tick budget. */
    ++ticks; net_poll_datagram_reply(2);
    assert(attempts>before);

    before=attempts; net_poll_rx_budget(32); assert(attempts==before);
    net_poll_rx_budget(0); assert(attempts==before);
#ifdef CONFIG_WLAN
    station.authorized = false;
    frames[0] = frames[1] = 40;
    pending[0] = pending[1] = 1;
    unsigned checked = port_checks, received = delivered[0], wired = delivered[1];
    before = attempts;
    net_poll_rx_budget(64);
    assert(attempts - before == 64 && port_checks - checked == 64);
    assert(delivered[0] == received && delivered[1] - wired == 32);
    assert(frames[0] == 8 && frames[1] == 8 && pending[0] && pending[1]);
    eapol = true;
    net_poll_rx_budget(32);
    assert(delivered[0] - received == 8 && delivered[1] - wired == 40);
    assert(!frames[0] && !frames[1] && !pending[0] && !pending[1]);
    eapol = false;
    frames[0] = 40;
    received = delivered[0]; before = attempts;
    net_poll_packets();
    assert(attempts - before == 32 && frames[0] == 24 && delivered[0] == received);
    frames[0] = 1;
    before = attempts;
    net_poll_datagram_reply(2);
    assert(attempts - before == 1 && !frames[0] && delivered[0] == received);
    station.authorized = true;
#endif
    down=true; frames[0]=1; pending[0]=1;
    unsigned old_delivered=delivered[0]; before=attempts;
    net_poll_rx_budget(32);
    assert(attempts-before==2 && !pending[0] && delivered[0]==old_delivered);
    puts("PASS network IRQ polling: bounded bursts, NIC fairness, drops and idle completion");
    return 0;
}

bool net_veth_pending(void) { return false; }
struct net_veth_frame *net_veth_receive(void) { return NULL; }

bool net_interface_is_ready(struct net_namespace *ns, uint32_t index)
{ return net_interface_is_up(ns, index); }
struct net_namespace *net_namespace_get(struct net_namespace *ns) { assert(!ns); return NULL; }
void net_namespace_put(struct net_namespace *ns) { assert(!ns); }
void kernel_free(void *p) { (void)p; }
