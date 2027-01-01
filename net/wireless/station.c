/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/console.h>
#include <reliefnt/heap.h>
#include <reliefnt/net_interface.h>
#include <reliefnt/net_ipv6.h>
#include <reliefnt/net_wlan.h>
#include <reliefnt/netlink.h>
#include <reliefnt/time.h>
#include <linux/errno.h>

#define WLAN_CONTROL_TIMEOUT_MS 5000u
#define WLAN_SCAN_TIMEOUT_MS 20000u
#define WLAN_STOP_RETRY_MS 100u
#define WLAN_EVENT_BUDGET 16u
#define WLAN_STATUS_UNSPECIFIED_FAILURE 1u
#define WLAN_REASON_LEAVING 3u

static uint32_t station_count;
static uint64_t last_token;
static const uint8_t empty_bssid[6];

/** @brief Retain and retry provider cancellation until its completion is observed.
 * @param iface Borrowed station whose carrier is managed independently.
 */
static void wlan_stop_radio(struct net_interface *iface);

/** @brief Reserve a nonzero operation identity across all providers.
 * @return A new token under network execution ownership.
 */
static uint64_t wlan_token(void)
{
    if (!++last_token) ++last_token;
    return last_token;
}

/** @brief Complete the current key operation exactly once before releasing its token.
 * @param iface Live station. @param error Native command result.
 */
static void wlan_key_done(struct net_interface *iface, int error)
{
    struct net_wlan_station *station = iface->wlan;
    uint64_t token = station->key_token;
    station->key_token = station->key_deadline_ms = 0;
    if (token) netlink_wlan_key_complete(iface->net_ns, iface->index, token, error);
}

/** @brief Check a report before retaining or exposing its fields.
 * @param bss Provider report. @return True for a bounded, unicast BSS record.
 */
static bool wlan_valid_bss(const struct net_wlan_bss *bss)
{
    return bss->network.ssid_len <= NET_WLAN_SSID_MAX && bss->network.frequency &&
           !(bss->network.bssid[0] & 1) &&
           __builtin_memcmp(bss->network.bssid, empty_bssid, sizeof(empty_bssid));
}

/** @brief Validate a complete IE chain and its agreement with the BSS SSID.
 * @param bss Checked bounded BSS. @param ies Atomic provider IE copy.
 * @return True for an empty legacy result or a complete chain with one SSID.
 * Security and unknown vendor elements retain their original bytes.
 */
static bool wlan_valid_ies(const struct net_wlan_bss *bss, const struct net_wlan_ies *ies)
{
    if (ies->request_length) return false;
    if (!ies->length) return true;
    if (ies->length > NET_WLAN_IE_MAX) return false;
    bool ssid = false;
    for (uint32_t offset = 0; offset < ies->length;) {
        if (ies->length - offset < 2) return false;
        const uint8_t *ie = ies->bytes + offset;
        if (ie[1] > ies->length - offset - 2) return false;
        if (!ie[0]) {
            if (ssid || ie[1] != bss->network.ssid_len ||
                __builtin_memcmp(ie + 2, bss->network.ssid, ie[1])) return false;
            ssid = true;
        }
        offset += 2u + ie[1];
    }
    return ssid;
}

/** @brief Insert or refresh one bounded cache entry.
 * @param cache Output BSS table. @param information Corresponding copied IEs.
 * @param count Number of occupied entries. @param bss Validated report to copy.
 * @param ies Optional validated IEs. An event-only refresh preserves cached IEs
 * when the SSID agrees and synthesizes a checked SSID for a new identity.
 */
static void wlan_cache_bss(struct net_wlan_bss *cache, struct net_wlan_ies *information,
                           uint32_t *count, const struct net_wlan_bss *bss,
                           const struct net_wlan_ies *ies)
{
    uint32_t index;
    for (index = 0; index < *count; ++index) {
        if (cache[index].network.frequency == bss->network.frequency &&
            !__builtin_memcmp(cache[index].network.bssid, bss->network.bssid, 6)) break;
    }
    if (index == NET_WLAN_BSS_MAX) return;
    struct net_wlan_ies *destination = &information[index];
    destination->request_length = 0;
    if (index == *count) {
        ++*count;
        destination->length = 0;
    } else if (cache[index].network.ssid_len != bss->network.ssid_len ||
               __builtin_memcmp(cache[index].network.ssid, bss->network.ssid, bss->network.ssid_len)) {
        destination->length = 0;
    }
    cache[index] = *bss;
    if (ies && ies->length) {
        destination->length = ies->length;
        __builtin_memcpy(destination->bytes, ies->bytes, ies->length);
    } else if (!destination->length) {
        destination->length = 2u + bss->network.ssid_len;
        destination->bytes[0] = 0;
        destination->bytes[1] = bss->network.ssid_len;
        __builtin_memcpy(destination->bytes + 2, bss->network.ssid, bss->network.ssid_len);
    }
}

/** @copydoc net_wlan_attach */
int net_wlan_attach(struct net_interface *iface)
{
    if (!netdev_wlan_present(iface->index)) return 0;
    struct net_wlan_station *station = kernel_malloc(sizeof(*station));
    if (!station) return -LINUX_ENOMEM;
    __builtin_memset(station, 0, sizeof(*station));
    int rc = netdev_wlan_capabilities(iface->index, &station->capabilities);
    if (!rc && (!station->capabilities.count || station->capabilities.count > NET_WLAN_CHANNEL_MAX))
        rc = -LINUX_EINVAL;
    if (!rc && station->capabilities.connect_timeout_ms &&
        (station->capabilities.connect_timeout_ms < WLAN_CONTROL_TIMEOUT_MS ||
         station->capabilities.connect_timeout_ms > 30000u))
        rc = -LINUX_EINVAL;
    for (uint32_t i = 0; !rc && i < station->capabilities.count; ++i) {
        uint32_t band = station->capabilities.channels[i].band;
        if (!station->capabilities.channels[i].frequency || band >= NET_WLAN_BAND_MAX) {
            rc = -LINUX_EINVAL;
            break;
        }
        bool has_rate = false;
        for (unsigned rate = 0; rate < NET_WLAN_RATE_MAX; ++rate)
            has_rate |= station->capabilities.bitrates[band][rate] != 0;
        if (!has_rate) rc = -LINUX_EINVAL;
    }
    if (rc) {
        kernel_free(station);
        return rc;
    }
    iface->wlan = station;
    ++station_count;
    return 0;
}

/** @copydoc net_wlan_detach */
void net_wlan_detach(struct net_interface *iface)
{
    if (!iface->wlan) return;
    wlan_key_done(iface, -LINUX_ENODEV);
    kernel_free(iface->wlan);
    iface->wlan = NULL;
    --station_count;
}

/** @copydoc net_wlan_present */
bool net_wlan_present(void)
{
    return station_count != 0;
}

/** @copydoc net_wlan_submit */
int net_wlan_submit(struct net_interface *iface, const struct net_wlan_request *request)
{
    if (!iface || !iface->wlan) return -LINUX_ENODEV;
    if (!iface->up) return -LINUX_ENETDOWN;
    struct net_wlan_station *station = iface->wlan;
    if (station->pending.command || station->stopping.command) return -LINUX_EBUSY;
    if (request->target.ssid_len > NET_WLAN_SSID_MAX) return -LINUX_EINVAL;
    if (request->security.ie_length > NET_WLAN_ASSOC_IE_MAX ||
        request->security.flags & ~(NET_WLAN_CONNECT_PRIVACY | NET_WLAN_CONNECT_CONTROL_PORT_NO_ENCRYPT |
                                    NET_WLAN_CONNECT_EXTERNAL_AUTH))
        return -LINUX_EINVAL;

    switch (request->command) {
    case NET_WLAN_SCAN:
        break;
    case NET_WLAN_CONNECT:
        if (!request->target.ssid_len) return -LINUX_EINVAL;
        if (request->target.bssid[0] & 1) return -LINUX_EINVAL;
        if (station->association) return -LINUX_EALREADY;
        if (request->security.wpa_versions &&
            !(station->capabilities.security & NET_WLAN_SECURITY_WPA2_PSK))
            return -LINUX_EOPNOTSUPP;
        if (request->security.mfp && !(station->capabilities.security & NET_WLAN_SECURITY_PMF))
            return -LINUX_EOPNOTSUPP;
        if (request->security.akm_suite == 0x000fac08u &&
            !(station->capabilities.security & NET_WLAN_SECURITY_SAE)) return -LINUX_EOPNOTSUPP;
        if (request->security.auth_type == 4 && request->security.akm_suite != 0x000fac08u)
            return -LINUX_EOPNOTSUPP;
        if (request->security.akm_suite == 0x000fac08u &&
            (request->security.auth_type != 4 || !request->security.mfp ||
             !(request->security.flags & NET_WLAN_CONNECT_EXTERNAL_AUTH))) return -LINUX_EOPNOTSUPP;
        break;
    case NET_WLAN_DISCONNECT:
        if (!station->association) return -LINUX_ENOTCONN;
        break;
    default:
        return -LINUX_EOPNOTSUPP;
    }

    struct net_wlan_request admitted = *request;
    admitted.token = wlan_token();
    int rc = netdev_wlan_submit(iface->index, &admitted);
    if (rc) return rc;
    station->pending = admitted;
    if (admitted.command == NET_WLAN_CONNECT) {
        station->controlled_port = admitted.security.wpa_versions != 0;
        station->authorized = false;
        station->external_auth = false;
    }
    station->staged_count = 0;
    uint64_t timeout = admitted.command == NET_WLAN_SCAN ? WLAN_SCAN_TIMEOUT_MS : WLAN_CONTROL_TIMEOUT_MS;
    if (admitted.command == NET_WLAN_CONNECT && station->capabilities.connect_timeout_ms)
        timeout = station->capabilities.connect_timeout_ms;
    station->deadline_ms = time_uptime_ms() + timeout;
    return 0;
}

/** @copydoc net_wlan_key_submit */
int net_wlan_key_submit(struct net_interface *iface, struct net_wlan_key_request *request)
{
    if (!iface || !iface->wlan) return -LINUX_ENODEV;
    if (!iface->up) return -LINUX_ENETDOWN;
    struct net_wlan_station *station = iface->wlan;
    if (!station->association) return -LINUX_ENOTCONN;
    if (station->key_token || station->stopping.command ||
        station->pending.command == NET_WLAN_DISCONNECT) return -LINUX_EBUSY;
    request->association = station->association;
    request->token = wlan_token();
    int rc = netdev_wlan_key(iface->index, request);
    if (rc) return rc;
    station->key_token = request->token;
    station->key_deadline_ms = time_uptime_ms() + WLAN_CONTROL_TIMEOUT_MS;
    return 0;
}

/** @copydoc net_wlan_auth_submit */
int net_wlan_auth_submit(struct net_interface *iface, struct net_wlan_auth_request *request)
{
    if (!iface || !iface->wlan) return -LINUX_ENODEV;
    if (!iface->up) return -LINUX_ENETDOWN;
    struct net_wlan_station *station = iface->wlan;
    if (!station->external_auth || station->pending.command != NET_WLAN_CONNECT ||
        station->stopping.command) return -LINUX_ENOTCONN;
    request->token = station->pending.token;
    int rc = netdev_wlan_auth(iface->index, request);
    if (!rc && request->operation == NET_WLAN_AUTH_STATUS) station->external_auth = false;
    return rc;
}

/** @brief Refresh route listeners and network discovery after a station carrier change.
 * @param iface Borrowed station with its new association state already visible.
 */
static void wlan_carrier_changed(struct net_interface *iface)
{
    bool usable = iface->up && iface->wlan->association && iface->wlan->authorized;
    if (!usable) net_arp_forget_interface(NULL, iface->index);
    int rc = net_ipv6_link_changed_on(NULL, iface->index, usable);
    if (rc) console_warn("[wlan] interface %u IPv6 link update failed: %d\n", iface->index, rc);
    netlink_network_changed(NULL);
}

/** @brief Retire the active association and publish its reason and former BSSID.
 * @param iface Borrowed station. @param reason IEEE 802.11 reason code.
 * @param local True if requested by the station.
 */
static void wlan_drop(struct net_interface *iface, uint16_t reason, bool local)
{
    struct net_wlan_station *station = iface->wlan;
    wlan_key_done(iface, -LINUX_ENOTCONN);
    if (!station->association) return;
    struct net_wlan_event event = {
        .type = NET_WLAN_LINK_LOST, .reason = reason, .bss = station->connected,
    };
    station->association = 0;
    station->owner_port = 0;
    station->authorized = false;
    station->controlled_port = false;
    station->connected = (struct net_wlan_bss){0};
    ++station->generation;
    wlan_carrier_changed(iface);
    netlink_wlan_event(iface, &event, local);
}

/** @brief Finish a scan, atomically replacing its cache only on success.
 * @param iface Borrowed station. @param event Validated scan completion.
 */
static void wlan_scan_done(struct net_interface *iface, const struct net_wlan_event *event)
{
    struct net_wlan_station *station = iface->wlan;
    if (!event->status) {
        station->scan_count = station->staged_count;
        __builtin_memcpy(station->scan, station->staged, station->scan_count * sizeof(*station->scan));
        __builtin_memcpy(station->scan_ies, station->staged_ies,
                          station->scan_count * sizeof(*station->scan_ies));
        ++station->generation;
    }
    station->pending = (struct net_wlan_request){0};
    station->staged_count = 0;
    netlink_wlan_event(iface, event, true);
}

/** @brief Check that a reported association belongs to the outstanding request.
 * @param requested Submitted station target. @param bss Provider-selected BSS.
 * @return True when the BSS matches the SSID and any requested BSSID or channel.
 */
static bool wlan_matches(const struct net_wlan_target *requested, const struct net_wlan_bss *bss)
{
    const struct net_wlan_target *actual = &bss->network;
    return wlan_valid_bss(bss) && requested->ssid_len == actual->ssid_len &&
           !__builtin_memcmp(requested->ssid, actual->ssid, requested->ssid_len) &&
           (!requested->frequency || requested->frequency == actual->frequency) &&
           (!__builtin_memcmp(requested->bssid, empty_bssid, 6) ||
            !__builtin_memcmp(requested->bssid, actual->bssid, 6));
}

/** @brief Validate the bounded response/request IE streams in a CONNECT event.
 * @param ies Copied provider information. @return True for two complete streams.
 */
static bool wlan_valid_connection_ies(const struct net_wlan_ies *ies)
{
    if (ies->length > NET_WLAN_IE_MAX || ies->request_length > NET_WLAN_IE_MAX - ies->length)
        return false;
    unsigned offset = 0;
    for (unsigned part = 0; part < 2; ++part) {
        unsigned end = offset + (part ? ies->request_length : ies->length);
        while (offset < end) {
            if (end - offset < 2 || ies->bytes[offset + 1] > end - offset - 2) return false;
            offset += 2 + ies->bytes[offset + 1];
        }
    }
    return true;
}

/** @brief Preserve connection deadlines and expose carrier only for a matching success.
 * @param iface Borrowed station. @param reported Provider completion, or a timeout.
 * Validates atomic association IEs before exposing them to netlink listeners.
 */
static void wlan_connect_done(struct net_interface *iface, const struct net_wlan_event *reported)
{
    struct net_wlan_station *station = iface->wlan;
    struct net_wlan_event event = *reported;
    if (event.timed_out) event.status = WLAN_STATUS_UNSPECIFIED_FAILURE;
    if (!wlan_valid_connection_ies(&station->incoming_ies)) {
        event.status = WLAN_STATUS_UNSPECIFIED_FAILURE;
        station->incoming_ies.length = station->incoming_ies.request_length = 0;
        wlan_stop_radio(iface);
    }
    if (!event.status && (!iface->up || !wlan_matches(&station->pending.target, &event.bss))) {
        event.status = WLAN_STATUS_UNSPECIFIED_FAILURE;
        wlan_stop_radio(iface);
    }
    if (event.status) station->owner_port = 0;
    station->external_auth = false;
    if (!event.status) {
        station->association = event.token;
        station->authorized = !station->controlled_port;
        station->connected = event.bss;
        wlan_cache_bss(station->scan, station->scan_ies, &station->scan_count, &event.bss, NULL);
        ++station->generation;
        wlan_carrier_changed(iface);
    }
    netlink_wlan_event(iface, &event, true);
    station->pending = (struct net_wlan_request){0};
}

/** @brief Consume one provider event without allowing stale completions to raise carrier.
 * @param iface Borrowed station. @param event Copied provider event.
 */
static void wlan_receive(struct net_interface *iface, const struct net_wlan_event *event)
{
    struct net_wlan_station *station = iface->wlan;
    if (!event->token) return;
    if (event->type == NET_WLAN_KEY_RESULT) {
        if (event->token == station->key_token)
            wlan_key_done(iface, event->error <= 0 ? event->error : -LINUX_EIO);
        return;
    }
    if (station->stopping.command && event->type == NET_WLAN_LINK_LOST &&
        event->token == station->stopping.token) {
        station->stopping = (struct net_wlan_request){0};
        return;
    }
    if (event->type == NET_WLAN_LINK_LOST) {
        bool local = station->pending.command == NET_WLAN_DISCONNECT &&
                     event->token == station->pending.token;
        if (local || event->token == station->association) {
            if (station->pending.command == NET_WLAN_DISCONNECT)
                station->pending = (struct net_wlan_request){0};
            wlan_drop(iface, event->reason, local);
        }
        return;
    }
    if (event->token != station->pending.token) return;
    if (station->pending.command == NET_WLAN_CONNECT &&
        station->pending.security.akm_suite == 0x000fac08u &&
        wlan_matches(&station->pending.target, &event->bss)) {
        if (event->type == NET_WLAN_EXTERNAL_AUTH_START && !station->external_auth &&
            wlan_valid_bss(&event->bss) && station->owner_port) {
            station->authenticating = event->bss;
            station->external_auth = true;
            netlink_wlan_event(iface, event, false);
            return;
        }
        if (event->type == NET_WLAN_MGMT_RECEIVED && station->external_auth &&
            !__builtin_memcmp(event->bss.network.bssid, station->authenticating.network.bssid, 6) &&
            event->bss.network.frequency == station->authenticating.network.frequency &&
            !station->incoming_ies.request_length && station->incoming_ies.length >= 30 &&
            station->incoming_ies.length <= NET_WLAN_IE_MAX) {
            netlink_wlan_event(iface, event, false);
            return;
        }
    }
    if (station->pending.command == NET_WLAN_SCAN) {
        if (event->type == NET_WLAN_SCAN_BSS && wlan_valid_bss(&event->bss) &&
            wlan_valid_ies(&event->bss, &station->incoming_ies)) {
            const struct net_wlan_target *filter = &station->pending.target;
            const struct net_wlan_target *network = &event->bss.network;
            if ((!filter->frequency || filter->frequency == network->frequency) &&
                (!filter->ssid_len || (filter->ssid_len == network->ssid_len &&
                 !__builtin_memcmp(filter->ssid, network->ssid, filter->ssid_len))))
                wlan_cache_bss(station->staged, station->staged_ies, &station->staged_count,
                                 &event->bss, &station->incoming_ies);
        }
        else if (event->type == NET_WLAN_SCAN_DONE)
            wlan_scan_done(iface, event);
    } else if (station->pending.command == NET_WLAN_CONNECT &&
               event->type == NET_WLAN_SCAN_BSS &&
               wlan_matches(&station->pending.target, &event->bss) &&
               wlan_valid_ies(&event->bss, &station->incoming_ies)) {
        wlan_cache_bss(station->scan, station->scan_ies, &station->scan_count,
                         &event->bss, &station->incoming_ies);
    } else if (station->pending.command == NET_WLAN_CONNECT &&
               event->type == NET_WLAN_CONNECT_RESULT) {
        wlan_connect_done(iface, event);
    }
}

/** @brief End an unanswered command without preserving a pending or connected state.
 * @param iface Borrowed station with its outstanding command.
 * @param timed_out True for a control deadline, false for down or provider failure.
 */
static void wlan_cancel(struct net_interface *iface, bool timed_out)
{
    struct net_wlan_station *station = iface->wlan;
    station->incoming_ies.length = station->incoming_ies.request_length = 0;
    struct net_wlan_event failed = {
        .status = WLAN_STATUS_UNSPECIFIED_FAILURE, .token = station->pending.token,
        .bss = {.network = station->pending.target}, .timed_out = timed_out,
    };
    switch (station->pending.command) {
    case NET_WLAN_SCAN:
        failed.type = NET_WLAN_SCAN_DONE;
        wlan_scan_done(iface, &failed);
        break;
    case NET_WLAN_CONNECT:
        failed.type = NET_WLAN_CONNECT_RESULT;
        wlan_connect_done(iface, &failed);
        break;
    case NET_WLAN_DISCONNECT:
        station->pending = (struct net_wlan_request){0};
        wlan_drop(iface, WLAN_REASON_LEAVING, true);
        break;
    }
}

/** @brief Submit a retained cancellation, retrying admission failures and lost completions.
 * @param iface Borrowed station. Admission stays closed until the provider acknowledges.
 */
static void wlan_stop_radio(struct net_interface *iface)
{
    struct net_wlan_station *station = iface->wlan;
    uint64_t now = time_uptime_ms();
    if (!station->stopping.command) {
        station->stopping = (struct net_wlan_request){
            .command = NET_WLAN_DISCONNECT, .token = wlan_token(), .reason = WLAN_REASON_LEAVING,
        };
        station->stop_retry_ms = now;
    }
    if (now < station->stop_retry_ms) return;
    int rc = netdev_wlan_submit(iface->index, &station->stopping);
    station->stop_retry_ms = now + (rc ? WLAN_STOP_RETRY_MS : WLAN_CONTROL_TIMEOUT_MS);
}

/** @copydoc net_wlan_down */
void net_wlan_down(struct net_interface *iface)
{
    struct net_wlan_station *station = iface->wlan;
    station->owner_port = 0;
    station->external_auth = false;
    wlan_key_done(iface, -LINUX_ENETDOWN);
    if (!station->pending.command && !station->association) return;
    wlan_cancel(iface, false);
    wlan_drop(iface, WLAN_REASON_LEAVING, true);
    wlan_stop_radio(iface);
}

/** @copydoc net_wlan_owner_released */
void net_wlan_owner_released(struct net_namespace *ns, uint32_t port)
{
    if (!port) return;
    for (uint32_t index = net_interface_next(ns, 0); index; index = net_interface_next(ns, index)) {
        struct net_interface *iface = net_interface_get(ns, index);
        if (iface->wlan && iface->wlan->owner_port == port) net_wlan_down(iface);
    }
}

/** @copydoc net_wlan_authorize */
int net_wlan_authorize(struct net_interface *iface, const uint8_t bssid[6], bool authorized)
{
    if (!iface || !iface->wlan || !iface->wlan->association) return -LINUX_ENOTCONN;
    struct net_wlan_station *station = iface->wlan;
    if (__builtin_memcmp(station->connected.network.bssid, bssid, 6)) return -LINUX_ENOENT;
    if (station->authorized != authorized) {
        station->authorized = authorized;
        wlan_carrier_changed(iface);
    }
    return 0;
}

/** @copydoc net_wlan_frame_allowed */
bool net_wlan_frame_allowed(const struct net_wlan_station *station, const void *frame, uint32_t length)
{
    if (!station) return true;
    if (!station->association) return false;
    if (station->authorized) return true;
    if (!frame || length < 14) return false;
    const uint8_t *ethernet = frame;
    return ethernet[12] == 0x88 && ethernet[13] == 0x8e;
}

/** @copydoc net_wlan_service */
void net_wlan_service(void)
{
    uint64_t now = time_uptime_ms();
    for (uint32_t index = net_interface_next(NULL, 0); index; index = net_interface_next(NULL, index)) {
        struct net_interface *iface = net_interface_get(NULL, index);
        struct net_wlan_station *station = iface->wlan;
        if (!station) continue;
        for (unsigned count = 0; count < WLAN_EVENT_BUDGET; ++count) {
            struct net_wlan_event event = {0};
            station->incoming_ies.length = station->incoming_ies.request_length = 0;
            int rc = netdev_wlan_poll_info(index, &event, &station->incoming_ies);
            if (rc < 0) {
                wlan_cancel(iface, false);
                wlan_drop(iface, WLAN_REASON_LEAVING, false);
                wlan_stop_radio(iface);
            }
            if (rc <= 0) break;
            wlan_receive(iface, &event);
        }
        if (station->pending.command && now >= station->deadline_ms) {
            wlan_cancel(iface, true);
            wlan_drop(iface, WLAN_REASON_LEAVING, true);
            wlan_stop_radio(iface);
        }
        if (station->key_token && now >= station->key_deadline_ms) {
            wlan_key_done(iface, -LINUX_ETIMEDOUT);
            wlan_cancel(iface, true);
            wlan_drop(iface, WLAN_REASON_LEAVING, true);
            wlan_stop_radio(iface);
        }
        if (station->stopping.command) wlan_stop_radio(iface);
    }
}
