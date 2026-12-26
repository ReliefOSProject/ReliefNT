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
static struct net_wlan_ies queued_ies[2][32];
static unsigned head[2], tail[2], submissions[2], carrier_updates[2], forgotten[2];
static struct net_wlan_request submitted[2];
static int admission, poll_error;
static uint32_t connect_timeout_ms;
static bool empty_bitrates;
static uint64_t now;

/** @brief Keep optional key work unsupported in the base station lifecycle fixture.
 * @param index Station identity. @param request Borrowed key request.
 * @return EOPNOTSUPP without retaining any secret bytes.
 */
int netdev_wlan_key(uint32_t index, const struct net_wlan_key_request *request)
{ (void)index; (void)request; return -LINUX_EOPNOTSUPP; }

/** @brief Keep optional external authentication unsupported in this lifecycle fixture.
 * @param index Station identity. @param request Borrowed authentication request.
 * @return EOPNOTSUPP without retaining the request.
 */
int netdev_wlan_auth(uint32_t index, const struct net_wlan_auth_request *request)
{ (void)index; (void)request; return -LINUX_EOPNOTSUPP; }

/** @brief Reject unexpected key ACKs in the ordinary station lifecycle cases.
 * @param ns Scope. @param index Station. @param token Key token. @param error Result.
 */
void netlink_wlan_key_complete(struct net_namespace *ns, uint32_t index, uint64_t token, int error)
{ (void)ns; (void)index; (void)token; (void)error; assert(false); }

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
{
    assert(netdev_wlan_present(index));
    *out = (struct net_wlan_capabilities){
        .count = 1, .connect_timeout_ms = connect_timeout_ms, .channels = {{2412, 0}},
        .bitrates = {{10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540}},
    };
    if (empty_bitrates) memset(out->bitrates, 0, sizeof(out->bitrates));
    return 0;
}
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
/** @brief Copy one atomic IE/event pair. @param index Identity.
 * @param out Writable event. @param ies Writable IEs. @return Event count or errno.
 */
int netdev_wlan_poll_info(uint32_t index, struct net_wlan_event *out, struct net_wlan_ies *ies)
{
    unsigned position = head[index - 2] % 32;
    ies->length = 0;
    int rc = netdev_wlan_poll(index, out);
    if (rc == 1) *ies = queued_ies[index - 2][position];
    return rc;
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
{
    (void)ns;
    const struct net_interface *iface = &interfaces[index - 2];
    assert(up == (iface->up && iface->wlan->association && iface->wlan->authorized));
    ++carrier_updates[index - 2];
    return 0;
}
/** @brief Consume route notifications. @param ns Scope. */
void netlink_network_changed(struct net_namespace *ns) { (void)ns; }
/** @brief Observe the last published completion. @param iface Device. @param event Completion. @param local Origin. */
void netlink_wlan_event(const struct net_interface *iface, const struct net_wlan_event *event, bool local)
{ (void)iface; (void)local; last_event = *event; }

/** @brief Queue a deterministic provider event. @param slot Device slot. @param event Copied completion. */
static void push(unsigned slot, struct net_wlan_event event)
{
    assert(tail[slot] - head[slot] < 32);
    queued_ies[slot][tail[slot] % 32].length = 0;
    queued_ies[slot][tail[slot] % 32].request_length = 0;
    queued[slot][tail[slot]++ % 32] = event;
}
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

/** @brief Cancel owned joins and links without changing administrative state. */
static void socket_owner_lifetime(void)
{
    struct net_wlan_station *station = interfaces[0].wlan;
    struct net_wlan_request join = {.command = NET_WLAN_CONNECT, .target = bss().network};
    assert(!net_wlan_submit(&interfaces[0], &join));
    uint64_t expired = station->pending.token;
    station->owner_port = 9462;
    net_wlan_owner_released(NULL, 0);
    net_wlan_owner_released(NULL, 9463);
    assert(station->pending.token == expired && station->owner_port == 9462);
    net_wlan_owner_released(NULL, 9462);
    assert(!station->pending.command && !station->owner_port && station->stopping.command);
    assert(interfaces[0].up && last_event.type == NET_WLAN_CONNECT_RESULT && last_event.status);
    push(0, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT, .token = expired, .bss = bss()});
    net_wlan_service();
    assert(!station->association);
    stopped(0);
    connect_station(0);
    connect_station(1);
    uint64_t other = interfaces[1].wlan->association;
    station->owner_port = 9462;
    interfaces[1].wlan->owner_port = 9463;
    assert(!net_wlan_submit(&interfaces[0], &(struct net_wlan_request){.command = NET_WLAN_SCAN}));
    net_wlan_owner_released(NULL, 9462);
    assert(!station->association && !station->pending.command && !station->owner_port);
    assert(station->stopping.command && interfaces[0].up);
    assert(interfaces[1].wlan->association == other && interfaces[1].wlan->owner_port == 9463);
    stopped(0);
    net_wlan_owner_released(NULL, 9463);
    assert(!interfaces[1].wlan->association && !interfaces[1].wlan->owner_port && interfaces[1].up);
    stopped(1);
    assert(!net_wlan_submit(&interfaces[0], &join));
    station->owner_port = 9462;
    push(0, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT, .token = submitted[0].token,
                                  .status = 17, .bss = bss()});
    net_wlan_service();
    assert(!station->owner_port && !station->association);
}

/** @brief Enforce EAPOL-only admission until the matching peer is authorized. */
static void controlled_port_lifetime(void)
{
    struct net_wlan_station *station = interfaces[0].wlan;
    struct net_wlan_request join = {.command = NET_WLAN_CONNECT, .target = bss().network};
    uint8_t ethernet[64] = {0};
    ethernet[12] = 0x88;
    ethernet[13] = 0x8e;
    assert(net_wlan_frame_allowed(NULL, ethernet, sizeof(ethernet)));
    assert(!net_wlan_frame_allowed(station, ethernet, sizeof(ethernet)));
    assert(!net_wlan_submit(&interfaces[0], &join));
    station->controlled_port = true;
    push(0, (struct net_wlan_event){.type = NET_WLAN_CONNECT_RESULT,
                                  .token = submitted[0].token, .bss = bss()});
    net_wlan_service();
    assert(station->association && !station->authorized);
    assert(net_wlan_frame_allowed(station, ethernet, sizeof(ethernet)));
    assert(!net_wlan_frame_allowed(station, ethernet, 13));
    assert(!net_wlan_frame_allowed(station, NULL, sizeof(ethernet)));
    ethernet[12] = 8;
    ethernet[13] = 0;
    assert(!net_wlan_frame_allowed(station, ethernet, sizeof(ethernet)));
    const uint8_t wrong[6] = {2, 3, 4, 5, 6, 7};
    assert(net_wlan_authorize(&interfaces[0], wrong, true) == -LINUX_ENOENT);
    assert(!station->authorized);
    unsigned before = carrier_updates[0];
    assert(!net_wlan_authorize(&interfaces[0], join.target.bssid, true));
    assert(station->authorized && carrier_updates[0] == before + 1);
    assert(net_wlan_frame_allowed(station, ethernet, sizeof(ethernet)));
    assert(!net_wlan_authorize(&interfaces[0], join.target.bssid, true));
    assert(carrier_updates[0] == before + 1);
    assert(!net_wlan_authorize(&interfaces[0], join.target.bssid, false));
    assert(!station->authorized && carrier_updates[0] == before + 2);
    assert(!net_wlan_frame_allowed(station, ethernet, sizeof(ethernet)));
    net_wlan_down(&interfaces[0]);
    assert(!station->authorized && !station->controlled_port);
    assert(net_wlan_authorize(&interfaces[0], join.target.bssid, true) == -LINUX_ENOTCONN);
    stopped(0);
}

/** @brief Verify atomic security IE caching, bounds and failed-scan preservation.
 * @param iface Connected or idle first fixture interface with no pending command.
 */
static void scan_information(struct net_interface *iface)
{
    struct net_wlan_station *station = iface->wlan;
    const struct net_wlan_request scan = {.command = NET_WLAN_SCAN};
    static const uint8_t security[] = {
        0, 4, 'T', 'e', 's', 't',
        48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
        1, 0, 0, 0x0f, 0xac, 2, 0, 0,
    };
    assert(!net_wlan_submit(iface, &scan));
    struct net_wlan_bss secured = bss();
    secured.capability = 0x11;
    push(0, (struct net_wlan_event){
        .type = NET_WLAN_SCAN_BSS, .token = submitted[0].token, .bss = secured,
    });
    struct net_wlan_ies *ies = &queued_ies[0][(tail[0] - 1) % 32];
    ies->length = sizeof(security);
    memcpy(ies->bytes, security, sizeof(security));
    push(0, (struct net_wlan_event){.type = NET_WLAN_SCAN_DONE, .token = submitted[0].token});
    net_wlan_service();
    assert(station->scan_count == 1 && station->scan[0].capability == 0x11);
    assert(station->scan_ies[0].length == sizeof(security));
    assert(!memcmp(station->scan_ies[0].bytes, security, sizeof(security)));

    for (unsigned malformed = 0; malformed < 5; ++malformed) {
        assert(!net_wlan_submit(iface, &scan));
        push(0, (struct net_wlan_event){
            .type = NET_WLAN_SCAN_BSS, .token = submitted[0].token, .bss = secured,
        });
        ies = &queued_ies[0][(tail[0] - 1) % 32];
        ies->length = sizeof(security);
        memcpy(ies->bytes, security, sizeof(security));
        if (malformed == 0) --ies->length;
        if (malformed == 1) ies->bytes[2] = 'X';
        if (malformed == 2) ies->bytes[6] = 0;
        if (malformed == 3) ies->length = NET_WLAN_IE_MAX + 1;
        if (malformed == 4) ies->bytes[0] = 221;
        net_wlan_service();
        assert(!station->staged_count);
        push(0, (struct net_wlan_event){
            .type = NET_WLAN_SCAN_DONE, .token = submitted[0].token, .status = 1,
        });
        net_wlan_service();
        assert(station->scan_count == 1 && station->scan_ies[0].length == sizeof(security));
        assert(!memcmp(station->scan_ies[0].bytes, security, sizeof(security)));
    }

    assert(!net_wlan_submit(iface, &scan));
    push(0, (struct net_wlan_event){
        .type = NET_WLAN_SCAN_BSS, .token = submitted[0].token, .bss = secured,
    });
    ies = &queued_ies[0][(tail[0] - 1) % 32];
    ies->length = NET_WLAN_IE_MAX;
    memcpy(ies->bytes, security, sizeof(security));
    for (unsigned offset = sizeof(security); offset < NET_WLAN_IE_MAX;) {
        unsigned bytes = NET_WLAN_IE_MAX - offset - 2;
        if (bytes > 255) bytes = 255;
        ies->bytes[offset] = 221;
        ies->bytes[offset + 1] = bytes;
        memset(ies->bytes + offset + 2, 0xab, bytes);
        offset += bytes + 2;
    }
    push(0, (struct net_wlan_event){.type = NET_WLAN_SCAN_DONE, .token = submitted[0].token});
    net_wlan_service();
    assert(station->scan_count == 1 && station->scan_ies[0].length == NET_WLAN_IE_MAX);
    assert(!memcmp(station->scan_ies[0].bytes, ies->bytes, NET_WLAN_IE_MAX));
}

/** @brief Preserve internally discovered RSN IEs and reject malformed association IEs. */
static void connection_information(void)
{
    struct net_interface *iface = &interfaces[0];
    struct net_wlan_station *station = iface->wlan;
    const struct net_wlan_request join = {.command = NET_WLAN_CONNECT, .target = bss().network};
    static const uint8_t information[] = {0, 4, 'T', 'e', 's', 't', 48, 2, 1, 0};
    for (unsigned malformed = 0; malformed < 5; ++malformed) {
        assert(!net_wlan_submit(iface, &join));
        push(0, (struct net_wlan_event){
            .type = NET_WLAN_SCAN_BSS, .token = submitted[0].token, .bss = bss(),
        });
        struct net_wlan_ies *ies = &queued_ies[0][(tail[0] - 1) % 32];
        ies->length = sizeof(information);
        memcpy(ies->bytes, information, sizeof(information));
        push(0, (struct net_wlan_event){
            .type = NET_WLAN_CONNECT_RESULT, .token = submitted[0].token, .bss = bss(),
        });
        ies = &queued_ies[0][(tail[0] - 1) % 32];
        ies->length = 4;
        memcpy(ies->bytes, "\x30\x02\x01\x00", 4);
        ies->request_length = 4;
        memcpy(ies->bytes + 4, "\x30\x02\x01\x00", 4);
        if (malformed == 1) ies->length = NET_WLAN_IE_MAX + 1;
        if (malformed == 2) ies->request_length = UINT32_MAX;
        if (malformed == 3) ies->bytes[1] = 3;
        if (malformed == 4) ies->bytes[5] = 3;
        net_wlan_service();
        if (!malformed) {
            assert(station->association && !last_event.status);
            bool found = false;
            for (unsigned i = 0; i < station->scan_count; ++i) {
                if (memcmp(station->scan[i].network.bssid, join.target.bssid, 6)) continue;
                assert(station->scan_ies[i].length == sizeof(information));
                assert(!memcmp(station->scan_ies[i].bytes, information, sizeof(information)));
                found = true;
            }
            assert(found);
            net_wlan_down(iface);
        } else assert(!station->association && last_event.status && station->stopping.command);
        stopped(0);
    }
}

/** @brief Exercise cancellation, stale reports and independent providers. @return Zero on success. */
int main(void)
{
    assert(!net_wlan_present());
    empty_bitrates = true;
    assert(net_wlan_attach(&interfaces[0]) == -LINUX_EINVAL);
    assert(!interfaces[0].wlan && !net_wlan_present());
    empty_bitrates = false;
    assert(!net_wlan_attach(&interfaces[0]) && !net_wlan_attach(&interfaces[1]));
    assert(net_wlan_present());
    struct net_wlan_request scan = {.command = NET_WLAN_SCAN};
    struct net_wlan_station *station = interfaces[0].wlan;
    admission = -LINUX_EBUSY;
    assert(net_wlan_submit(&interfaces[0], &scan) == -LINUX_EBUSY && !station->pending.command);
    admission = 0;
    assert(!net_wlan_submit(&interfaces[0], &scan));
    assert(station->deadline_ms == now + 20000);
    uint64_t scan_token = station->pending.token;
    now += 6000;
    net_wlan_service();
    assert(station->pending.command == NET_WLAN_SCAN);
    push(0, (struct net_wlan_event){.type = NET_WLAN_SCAN_DONE, .token = scan_token});
    net_wlan_service();
    assert(!station->pending.command && station->generation == 1);

    scan_information(&interfaces[0]);

    connect_station(0);
    connect_station(1);
    uint64_t other = interfaces[1].wlan->association;

    /* A timed-out scan must also retire the association stopped by cancellation. */
    assert(!net_wlan_submit(&interfaces[0], &scan));
    uint64_t expired = station->pending.token;
    now += 20000;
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
    socket_owner_lifetime();
    controlled_port_lifetime();
    connection_information();
    net_wlan_detach(&interfaces[0]);
    net_wlan_detach(&interfaces[1]);
    assert(!net_wlan_present());
    const uint32_t invalid_timeouts[] = {1, 4999, 30001, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(invalid_timeouts) / sizeof(*invalid_timeouts); ++i) {
        connect_timeout_ms = invalid_timeouts[i];
        assert(net_wlan_attach(&interfaces[0]) == -LINUX_EINVAL);
        assert(!interfaces[0].wlan && !net_wlan_present());
    }
    const uint32_t valid_timeouts[] = {5000, 30000};
    for (unsigned i = 0; i < sizeof(valid_timeouts) / sizeof(*valid_timeouts); ++i) {
        connect_timeout_ms = valid_timeouts[i];
        assert(!net_wlan_attach(&interfaces[0]));
        station = interfaces[0].wlan;
        assert(!net_wlan_submit(&interfaces[0], &join));
        assert(station->deadline_ms == now + connect_timeout_ms);
        now += connect_timeout_ms - 1;
        net_wlan_service();
        assert(station->pending.command == NET_WLAN_CONNECT);
        ++now;
        net_wlan_service();
        assert(last_event.timed_out && station->stopping.command);
        stopped(0);
        net_wlan_detach(&interfaces[0]);
    }
    assert(!net_wlan_present());
    puts("wlan station cancellation, timeout, stale events and isolation passed");
    return 0;
}
