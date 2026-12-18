/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <reliefnt/console.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_wlan.h>
#include <linux/errno.h>

static struct net_interface interfaces[2] = {{.index = 2, .up = true}, {.index = 3, .up = true}};
static struct net_wlan_event queued[2][32], last_event;
static unsigned head[2], tail[2], submissions[2], carrier_updates[2], forgotten[2];
static struct net_wlan_request submitted[2];
static int admission, poll_error;
static uint64_t now;

/** @brief Provide bounded station allocations. @param size Bytes. @return Owned memory. */
void *kernel_malloc(size_t size) { return malloc(size); }
/** @brief Release a station allocation. @param memory Owned memory. */
void kernel_free(void *memory) { free(memory); }
/** @brief Supply a deterministic clock. @return Fixture milliseconds. */
uint64_t time_uptime_ms(void) { return now; }
/** @brief Consume optional warnings. @param level Severity. @param fmt Format string. */
void console_log(enum console_log_level level, const char *fmt, ...) { (void)level; (void)fmt; }
/** @brief Model two registered providers. @param index Identity. @return Presence. */
bool netdev_wlan_present(uint32_t index) { return index == 2 || index == 3; }
/** @brief Copy one channel. @param index Identity. @param out Writable capabilities. @return Zero. */
int netdev_wlan_capabilities(uint32_t index, struct net_wlan_capabilities *out)
{ assert(netdev_wlan_present(index)); *out = (struct net_wlan_capabilities){.count = 1, .channels = {{2412, 0}}}; return 0; }
/** @brief Admit or reject a copied command. @param index Identity. @param request Command. @return Configured errno. */
int netdev_wlan_submit(uint32_t index, const struct net_wlan_request *request)
{
    ++submissions[index - 2];
    if (admission) return admission;
    submitted[index - 2] = *request;
    return 0;
}
/** @brief Drain one provider queue. @param index Identity. @param out Event. @return Event count or errno. */
int netdev_wlan_poll(uint32_t index, struct net_wlan_event *out)
{
    if (poll_error) return poll_error;
    unsigned slot = index - 2;
    if (head[slot] == tail[slot]) return 0;
    *out = queued[slot][head[slot]++ % 32];
    return 1;
}
/** @brief Enumerate both devices. @param ns Unused scope. @param after Previous identity. @return Next identity. */
uint32_t net_interface_next(struct net_namespace *ns, uint32_t after)
{ (void)ns; return after < 2 ? 2 : after < 3 ? 3 : 0; }
/** @brief Borrow one fixture interface. @param ns Scope. @param index Identity. @return Interface. */
struct net_interface *net_interface_get(struct net_namespace *ns, uint32_t index)
{ (void)ns; assert(netdev_wlan_present(index)); return &interfaces[index - 2]; }
/** @brief Observe cache invalidation. @param ns Scope. @param index Identity. */
void net_arp_forget_interface(struct net_namespace *ns, uint32_t index)
{ (void)ns; ++forgotten[index - 2]; }
/** @brief Observe carrier changes. @param ns Scope. @param index Identity. @param up Carrier. @return Zero. */
int net_ipv6_link_changed_on(struct net_namespace *ns, uint32_t index, bool up)
{ (void)ns; assert(up == (interfaces[index - 2].up && interfaces[index - 2].wlan->association)); ++carrier_updates[index - 2]; return 0; }
/** @brief Consume route notifications. @param ns Scope. */
void netlink_network_changed(struct net_namespace *ns) { (void)ns; }
/** @brief Observe the last published completion. @param iface Device. @param event Completion. @param local Origin. */
void netlink_wlan_event(const struct net_interface *iface, const struct net_wlan_event *event, bool local)
{ (void)iface; (void)local; last_event = *event; }

/** @brief Queue a deterministic provider event. @param slot Device slot. @param event Copied completion. */
static void push(unsigned slot, struct net_wlan_event event)
{ assert(tail[slot] - head[slot] < 32); queued[slot][tail[slot]++ % 32] = event; }
/** @brief Construct a valid open BSS. @return Fixture BSS. */
static struct net_wlan_bss bss(void)
{
    struct net_wlan_bss result = {.network = {.frequency = 2412, .bssid = {2, 1, 2, 3, 4, 5}, .ssid_len = 4}};
    memcpy(result.network.ssid, "Test", 4);
    return result;
}
/** @brief Acknowledge retained cancellation. @param slot Station slot. */
static void stopped(unsigned slot)
{
    push(slot, (struct net_wlan_event){.type = NET_WLAN_LINK_LOST, .token = interfaces[slot].wlan->stopping.token});
    net_wlan_service();
    assert(!interfaces[slot].wlan->stopping.command);
}
/** @brief Associate the selected station. @param slot Station slot. */
static void connect_station(unsigned slot)
{
    struct net_wlan_request request = {.command = NET_WLAN_CONNECT, .target = bss().network};
    assert(!net_wlan_submit(&interfaces[slot], &request));
    push(slot, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT, .token = submitted[slot].token, .bss = bss()});
    net_wlan_service();
    assert(interfaces[slot].wlan->association);
}

/** @brief Exercise cancellation, stale reports and independent providers. @return Zero on success. */
int main(void)
{
    assert(!net_wlan_present());
    assert(!net_wlan_attach(&interfaces[0]) && !net_wlan_attach(&interfaces[1]));
    assert(net_wlan_present());
    struct net_wlan_request scan = {.command = NET_WLAN_SCAN};
    struct net_wlan_station *station = interfaces[0].wlan;
    admission = -LINUX_EBUSY;
    assert(net_wlan_submit(&interfaces[0], &scan) == -LINUX_EBUSY && !station->pending.command);
    admission = 0;
    connect_station(0);
    connect_station(1);
    uint64_t other = interfaces[1].wlan->association;

    /* A timed-out scan must also retire the association stopped by cancellation. */
    assert(!net_wlan_submit(&interfaces[0], &scan));
    uint64_t expired = station->pending.token;
    now += 5000;
    admission = -LINUX_EBUSY;
    net_wlan_service();
    assert(!station->association && station->stopping.command && forgotten[0]);
    assert(interfaces[1].wlan->association == other);
    assert(net_wlan_submit(&interfaces[0], &scan) == -LINUX_EBUSY);
    unsigned count = submissions[0];
    now += 99;
    net_wlan_service();
    assert(submissions[0] == count);
    admission = 0;
    ++now;
    net_wlan_service();
    uint64_t stop_token = station->stopping.token;
    assert(submitted[0].token == stop_token);
    now += 5000;
    net_wlan_service();
    assert(submitted[0].token == stop_token && submissions[0] == count + 2);
    push(0, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT, .token = expired, .bss = bss()});
    net_wlan_service();
    assert(!station->association);
    stopped(0);

    /* Cancel a join on down and ignore its delayed success. */
    struct net_wlan_request join = {.command = NET_WLAN_CONNECT, .target = bss().network};
    assert(!net_wlan_submit(&interfaces[0], &join));
    expired = station->pending.token;
    interfaces[0].up = false;
    net_wlan_down(&interfaces[0]);
    assert(last_event.status && !last_event.timed_out);
    push(0, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT, .token = expired, .bss = bss()});
    net_wlan_service();
    assert(!station->association);
    stopped(0);
    assert(net_wlan_submit(&interfaces[0], &scan) == -LINUX_ENETDOWN);
    interfaces[0].up = true;

    /* Preserve the requested BSSID and distinguish silence from peer rejection. */
    assert(!net_wlan_submit(&interfaces[0], &join));
    now += 5000;
    net_wlan_service();
    assert(last_event.type == NET_WLAN_CONNECT_RESULT && last_event.status && last_event.timed_out);
    assert(!memcmp(last_event.bss.network.bssid, join.target.bssid, 6));
    assert(!station->association && station->stopping.command);
    stopped(0);
    assert(!net_wlan_submit(&interfaces[0], &join));
    push(0, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT, .token = submitted[0].token,
                                  .status = 17, .bss = bss()});
    net_wlan_service();
    assert(last_event.status == 17 && !last_event.timed_out && !station->association);

    /* A mismatched provider success is rejected and its radio is stopped. */
    assert(!net_wlan_submit(&interfaces[0], &join));
    struct net_wlan_bss wrong = bss();
    wrong.network.ssid[0] = 'X';
    push(0, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT, .token = submitted[0].token, .bss = wrong});
    net_wlan_service();
    assert(last_event.status && !station->association && station->stopping.command);
    stopped(0);
    connect_station(0);
    poll_error = -LINUX_EIO;
    net_wlan_service();
    assert(!station->association && !interfaces[1].wlan->association);
    poll_error = 0;
    stopped(0);
    stopped(1);
    assert(carrier_updates[0] >= 4);
    net_wlan_detach(&interfaces[0]);
    net_wlan_detach(&interfaces[1]);
    assert(!net_wlan_present());
    puts("wlan station cancellation, timeout, stale events and isolation passed");
    return 0;
}
