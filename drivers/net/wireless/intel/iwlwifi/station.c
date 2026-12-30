/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/string.h>
#include <linux/ktime.h>
#include "station.h"
#include "data.h"
#include "security.h"
#include "auth.h"
#include "transport_internal.h"

/** @brief Check the selected peer against a binary request filter.
 * @param target Optional SSID/BSSID/channel filter. @param bss Copied BSS.
 * @return True when every specified selector matches.
 */
static bool station_matches(const struct iwl9000_scan_target *target, const struct iwl9000_bss_info *bss)
{
    static const uint8_t empty[6];
    return (!target->frequency || target->frequency == bss->network.frequency) &&
           (!target->ssid_len || (target->ssid_len == bss->network.ssid_len &&
            !__builtin_memcmp(target->ssid, bss->network.ssid, target->ssid_len))) &&
           (!__builtin_memcmp(target->bssid, empty, 6) ||
            !__builtin_memcmp(target->bssid, bss->network.bssid, 6));
}

static struct cfg80211_bss *iwl9000_inform_bss(struct iwl9000_station *station,
                                                 const struct iwl9000_bss *result)
{
    const struct iwl9000_bss_info *info = &result->bss;
    struct wiphy *wiphy = station->netdev->ieee80211_ptr->wiphy;
    struct ieee80211_channel *channel = ieee80211_get_channel(wiphy, info->network.frequency);
    if (!channel || result->ie_size > sizeof(result->ies)) return NULL;
    struct cfg80211_inform_bss data = {
        .chan = channel, .signal = info->signal_mbm, .boottime_ns = ktime_get_boottime_ns(),
    };
    return cfg80211_inform_bss_data(wiphy, &data,
        result->probe_response ? CFG80211_BSS_FTYPE_PRESP : CFG80211_BSS_FTYPE_BEACON,
        info->network.bssid, result->tsf, info->capability, info->beacon_interval,
        result->ies, result->ie_size, GFP_KERNEL);
}

void iwl9000_scan_complete(struct iwl9000_station *station, bool aborted)
{
    struct cfg80211_scan_request *request = station->scan_request;
    if (!request) return;
    struct cfg80211_scan_info info = { .aborted = aborted || station->abort_scan };
    station->scan_request = NULL;
    station->abort_scan = false;
    cfg80211_scan_done(request, &info);
}

/** @brief Revoke copied external-auth operations under the station mailbox lock.
 * @param station Retained controller with lock held. Old ring storage is
 * unreachable after the token and indices are cleared. Contains no SAE secrets.
 */
static void station_auth_reset(struct iwl9000_station *station)
{
    station->auth_token = 0;
    station->auth_read = station->auth_count = 0;
    station->auth_status_pending = station->auth_has_pmkid = false;
    __builtin_memset(station->auth_pmkid, 0, sizeof(station->auth_pmkid));
}

/** @brief Recognize EAPOL exchanged directly with the selected authenticator.
 * @param ethernet Complete Ethernet frame. @param size Readable bytes.
 * @param bssid Current AP. @param receive Whether the AP is the source.
 * @return True for EAPOL addressed to the peer or the PAE group.
 */
static bool station_eapol(const uint8_t *ethernet, uint32_t size, const uint8_t bssid[6], bool receive)
{
    static const uint8_t pae[6] = {1, 0x80, 0xc2, 0, 0, 3};
    if (size < 14 || ethernet[12] != 0x88 || ethernet[13] != 0x8e) return false;
    if (receive) return !__builtin_memcmp(ethernet + 6, bssid, 6) &&
                        (!(ethernet[0] & 1u) || !__builtin_memcmp(ethernet, pae, 6));
    return !__builtin_memcmp(ethernet, bssid, 6) || !__builtin_memcmp(ethernet, pae, 6);
}

/** @brief Change carrier and retire packets and RX sequence history of the former generation.
 * @param station Exclusive worker. @param token New association or zero.
 * @return Former association token. A concurrently queued cancellation
 * prevents carrier publication.
 */
static uint64_t station_carrier(struct iwl9000_station *station, uint64_t token)
{
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    if (station->closing || station->mailbox.command == NL80211_CMD_DISCONNECT) token = 0;
    uint64_t previous = station->association;
    station->association = token;
    if (token) __builtin_memcpy(station->associated_bssid, station->peer.bss.network.bssid, 6);
    else __builtin_memset(station->associated_bssid, 0, 6);
    station->tx_read = station->tx_count = station->rx_read = station->rx_count = 0;
    station->receive_sequence_valid = 0;
    spin_unlock_irqrestore(&station->lock, flags);
    return previous;
}

/** @brief Match a complete MQ descriptor to the current association's channel.
 * @param station Exclusive worker with a selected peer.
 * @param event Borrowed notification, which may carry a non-MPDU event.
 * @return True only for an MPDU on the selected channel. Runs before frame
 * parsing so off-channel notifications cannot change replay or sequence state.
 */
static bool station_receive_channel(const struct iwl9000_station *station,
                                      const struct iwl9000_notification *event)
{
    if (event->group || event->opcode != IWM_REPLY_RX_MPDU_CMD ||
        event->size < sizeof(struct iwm_rx_mpdu_desc)) return false;
    struct iwm_rx_mpdu_desc descriptor;
    __builtin_memcpy(&descriptor, event->data, sizeof(descriptor));
    uint32_t frequency = station->peer.bss.network.frequency;
    uint32_t channel = frequency == 2484 ? 14 : frequency < 2500 ?
                       (frequency - 2407) / 5 : (frequency - 5000) / 5;
    return descriptor.v1.channel == channel;
}

/** @brief Suppress successfully received unicast retries on the current channel.
 * @param station Exclusive worker with an associated peer.
 * @param event Checked MQ event whose MPDU passed complete data validation.
 * @return True for new unicast or group data. Tracks
 * the last sequence control independently for each QoS TID and non-QoS data.
 * Sequence wrap needs no ordering assumption. Multicast does not change the
 * unicast history. Called only after decryption/framing and plaintext policy.
 */
static bool station_receive_sequence(struct iwl9000_station *station,
                                       const struct iwl9000_notification *event)
{
    const uint8_t *frame = event->data + sizeof(struct iwm_rx_mpdu_desc);
    if (frame[4] & 1u) return true;
    unsigned tid = frame[0] & 0x80u ? frame[24] & 15u : 16u;
    uint16_t sequence = (uint16_t)frame[22] | (uint16_t)frame[23] << 8;
    uint32_t mask = 1u << tid;
    if ((frame[1] & 8u) && (station->receive_sequence_valid & mask) &&
        station->receive_sequence[tid] == sequence) return false;
    station->receive_sequence[tid] = sequence;
    station->receive_sequence_valid |= mask;
    return true;
}

/** @brief Decode notifications into copied worker state without issuing commands.
 * @param argument Retained station. @param event Borrowed checked transport event.
 * @return Zero or a preceding firmware-consumer errno. Air-frame errors drop.
 */
static int station_notification(void *argument, const struct iwl9000_notification *event)
{
    struct iwl9000_station *station = argument;
    int rc = station->previous ? station->previous(station->previous_context, event) : 0;
    if (rc || station->phase == IWL9000_STATION_IDLE ||
        (station->phase == IWL9000_STATION_SCAN && !station->context.associated) ||
        station->phase == IWL9000_STATION_FAILED) return rc;
    if (!station_receive_channel(station, event)) return 0;
    rc = iwl9000_receive_bss(&station->radio->regulatory, event, &station->bss_scratch);
    if (rc == 1 && station->bss_scratch.bss.network.frequency == station->peer.bss.network.frequency &&
        !__builtin_memcmp(station->bss_scratch.bss.network.bssid, station->peer.bss.network.bssid, 6)) {
        struct iwl9000_peer peer;
        if (!iwl9000_peer_parse(&station->bss_scratch, &peer)) {
            /* Probe responses omit TIM. Retain the last checked beacon's DTIM. */
            if (peer.dtim_period) {
                station->peer.dtim_period = peer.dtim_period;
                station->peer.dtim_count = peer.dtim_count;
                station->peer.tsf = peer.tsf;
                station->peer.system_time = peer.system_time;
                station->last_beacon_us = station->transport->ops->now_us(station->transport->context);
            }
            station->peer.bss.signal_mbm = peer.bss.signal_mbm;
        }
    }
    if (station->phase == IWL9000_STATION_AUTH && station->auth_sent &&
        station->security.akm_suite == IWL9000_AKM_SAE) {
        uint32_t size;
        rc = iwl9000_auth_receive(station->mac, &station->peer, event,
            station->bss_scratch.ies, sizeof(station->bss_scratch.ies), &size);
        if (rc == 1) {
            const struct iwl9000_bss_info *peer = &station->peer.bss;
            rc = cfg80211_rx_mgmt(station->netdev->ieee80211_ptr, peer->network.frequency,
                peer->signal_mbm / 100, station->bss_scratch.ies, size, 0) ? 0 : -ENOENT;
        }
        if (rc < 0) ++station->dropped_frames;
    }
    struct iwl9000_mlme_response response;
    if (station->context.associated && station->peer.mfp &&
        station->keys.slots[IWL9000_KEY_PAIRWISE_SLOT].installed)
        rc = iwl9000_pmf_receive(&station->pmf, &station->keys, station->radio->nvm.mac,
                                   &station->peer, event, &response);
    else rc = iwl9000_mlme_receive(station->radio->nvm.mac, &station->peer, event, &response);
    if (rc < 0) ++station->dropped_frames;
    if (rc == 1 && (!station->response_pending || response.type == IWL9000_MLME_DISCONNECTED)) {
        bool expected = response.type == IWL9000_MLME_DISCONNECTED ||
                        (response.type == IWL9000_MLME_AUTHENTICATED &&
                         station->phase == IWL9000_STATION_AUTH &&
                         station->security.akm_suite != IWL9000_AKM_SAE) ||
                        (response.type == IWL9000_MLME_ASSOCIATED && station->phase == IWL9000_STATION_ASSOC);
        if (expected) {
            station->response = response;
            station->response_pending = true;
            if (response.type == IWL9000_MLME_DISCONNECTED && station->context.associated)
                station_carrier(station, 0);
        }
    }
    if (!station->context.associated) return 0;
    uint32_t size = 0;
    rc = iwl9000_mpdu_decapsulate_secure(station->radio->nvm.mac, station->peer.bss.network.bssid,
        event, &station->keys, station->ethernet, sizeof(station->ethernet), &size);
    if (rc != 1) {
        if (rc < 0) ++station->dropped_frames;
        return 0;
    }
    if (station->security.wpa_versions) {
        const uint8_t *mpdu = event->data + sizeof(struct iwm_rx_mpdu_desc);
        bool eapol = station_eapol(station->ethernet, size, station->peer.bss.network.bssid, true);
        if (!(mpdu[1] & 0x40u) && !eapol) {
            ++station->dropped_frames;
            return 0;
        }
    }
    if (!station_receive_sequence(station, event)) {
        ++station->dropped_frames;
        return 0;
    }
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    if (station->association && station->rx_count < IWL9000_STATION_SLOTS) {
        unsigned index = (station->rx_read + station->rx_count) % IWL9000_STATION_SLOTS;
        struct iwl9000_station_frame *packet = &station->receive[index];
        packet->association = station->association;
        packet->size = size;
        __builtin_memcpy(packet->bytes, station->ethernet, size);
        ++station->rx_count;
    } else ++station->dropped_frames;
    spin_unlock_irqrestore(&station->lock, flags);
    return 0;
}

/** @brief Retire keys only after the AP resources and their TX have drained.
 * @param station Exclusive worker. @return Context teardown errno.
 */
static int station_close_context(struct iwl9000_station *station)
{
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    station_auth_reset(station);
    spin_unlock_irqrestore(&station->lock, flags);
    int rc = iwl9000_context_close(&station->context);
    if (!rc) {
        memzero_explicit(&station->keys, sizeof(station->keys));
        __builtin_memset(&station->pmf, 0, sizeof(station->pmf));
        __builtin_memset(&station->security, 0, sizeof(station->security));
    }
    return rc;
}

/** @copydoc iwl9000_station_initialize */
int iwl9000_station_initialize(struct iwl9000_station *station, struct iwl9000_radio *radio,
                                struct iwl9000_transport *transport,
                                const struct iwl9000_firmware *firmware)
{
    if (!station || !radio || !transport || !firmware ||
        radio->phase != IWL9000_RADIO_FIRMWARE_READY || station->attached) return -EINVAL;
    spin_lock_init(&station->lock);
    station->radio = radio;
    station->transport = transport;
    station->firmware = firmware;
    __builtin_memcpy(station->mac, radio->nvm.mac, sizeof(station->mac));
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i)
        if (radio->nvm.channels[i].enabled) station->channel_mask |= UINT64_C(1) << i;
    int rc = iwl9000_context_initialize(&station->context, transport, firmware,
                                        &radio->nvm, &radio->regulatory);
    if (rc) return rc;
    station->previous = transport->notification;
    station->previous_context = transport->notification_context;
    transport->notification = station_notification;
    transport->notification_context = station;
    station->attached = true;
    station->online = true;
    return 0;
}

/** @copydoc iwl9000_station_submit */
int iwl9000_station_submit(struct iwl9000_station *station, const struct iwl9000_mlme_request *request)
{
    if (!station || !request || !request->token ||
        request->target.ssid_len > IEEE80211_MAX_SSID_LEN || (request->target.bssid[0] & 1u) ||
        (request->command != NL80211_CMD_TRIGGER_SCAN && request->command != NL80211_CMD_CONNECT &&
         request->command != NL80211_CMD_DISCONNECT) ||
        (request->command == NL80211_CMD_CONNECT && !request->target.ssid_len)) return -EINVAL;
    if (request->command == NL80211_CMD_CONNECT) {
        int rc = iwl9000_security_validate(&request->security);
        if (rc) return rc;
        if (request->security.wpa_versions && !iwl9000_firmware_key_version(station->firmware))
            return -EOPNOTSUPP;
        if (request->security.mfp && !(station->firmware->flags & IWM_UCODE_TLV_FLAGS_MFP))
            return -EOPNOTSUPP;
    }
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    int rc = 0;
    if (station->closing || !station->online)
        rc = -ENETDOWN;
    else if (request->command == NL80211_CMD_CONNECT && station->association)
        rc = -EALREADY;
    else if (request->command != NL80211_CMD_DISCONNECT &&
             (station->mailbox.command || station->current.command))
        rc = -EBUSY;
    else {
        if (request->command == NL80211_CMD_DISCONNECT) {
            station->association = 0;
            station_auth_reset(station);
        }
        station->mailbox = *request;
    }
    spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @brief Clear the worker's current command under mailbox ownership.
 * @param station Exclusive worker. Concurrent submit can observe completion.
 */
static void station_complete(struct iwl9000_station *station)
{
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    station_auth_reset(station);
    __builtin_memset(&station->current, 0, sizeof(station->current));
    spin_unlock_irqrestore(&station->lock, flags);
}

/** @brief Finish the current connection after success, rejection or timeout.
 * @param station Exclusive worker. @param status IEEE result status.
 * @param timeout Whether a driver deadline expired. @return Event queue errno.
 */
static int station_connect_result(struct iwl9000_station *station, uint16_t status, bool timeout)
{
    const struct iwl9000_scan_target *ap = &station->peer.bss.network;
    if (!ap->frequency) ap = &station->current.target;
    struct cfg80211_bss *bss = NULL;
    if (!status) {
        bss = iwl9000_inform_bss(station, &station->radio->scan.results[station->selected_index]);
        if (!bss) return -ENOMEM;
    }
    u64 token = station->current.token;
    station_carrier(station, status ? 0 : token);
    station->connection_token = status ? 0 : token;
    station->phase = status ? IWL9000_STATION_IDLE : IWL9000_STATION_CONNECTED;
    bool associated = station->response.type == IWL9000_MLME_ASSOCIATED;
    cfg80211_connect_bss(station->netdev, ap->bssid, bss,
        associated ? station->association_ies : NULL, associated ? station->association_ie_length : 0,
        associated ? station->response.ies : NULL, associated ? station->response.ie_length : 0,
        timeout ? -1 : status, GFP_KERNEL, NL80211_TIMEOUT_UNSPECIFIED);
    station_complete(station);
    return 0;
}

/** @brief Close channel/association resources before publishing a failed join.
 * @param station Exclusive worker. @param status IEEE status.
 * @param timeout Deadline expiry flag. @return Context/event errno.
 */
static int station_join_failed(struct iwl9000_station *station, uint16_t status, bool timeout)
{
    station_carrier(station, 0);
    int rc = station_close_context(station);
    if (rc) return rc;
    return station_connect_result(station, status ? status : 1, timeout);
}

/** @brief Drain copied SAE TX before consuming userspace's final authentication result.
 * @param station Exclusive worker on the protected authentication channel.
 * @return Zero or firmware/event errno. EAGAIN preserves the ring head. An
 * admitted failure or invalid PMKID completes CONNECT after context teardown.
 */
static int station_auth_service(struct iwl9000_station *station)
{
    for (unsigned budget = 0; budget < IWL9000_AUTH_TX_SLOTS; ++budget) {
        uint64_t flags;
        spin_lock_irqsave(&station->lock, flags);
        if (!station->auth_token) {
            spin_unlock_irqrestore(&station->lock, flags);
            return 0;
        }
        if (!station->auth_count) {
            if (!station->auth_status_pending) {
                spin_unlock_irqrestore(&station->lock, flags);
                return 0;
            }
            uint16_t status = station->auth_status;
            bool has_pmkid = station->auth_has_pmkid;
            uint8_t pmkid[16];
            __builtin_memcpy(pmkid, station->auth_pmkid, sizeof(pmkid));
            station_auth_reset(station);
            spin_unlock_irqrestore(&station->lock, flags);
            if (!status && has_pmkid && iwl9000_security_pmkid(&station->security, pmkid))
                status = 1;
            if (status) return station_join_failed(station, status, false);
            __builtin_memset(&station->response, 0, sizeof(station->response));
            station->response.type = IWL9000_MLME_AUTHENTICATED;
            station->response_pending = true;
            return 0;
        }
        const struct iwl9000_auth_frame *frame = &station->auth_frames[station->auth_read];
        uint16_t size = (uint16_t)frame->length;
        __builtin_memcpy(station->mpdu, frame->bytes, size);
        spin_unlock_irqrestore(&station->lock, flags);
        int rc = iwl9000_transport_transmit(station->transport, station->context.queue,
                                              station->mpdu, size);
        if (rc == -EAGAIN) return 0;
        if (rc) return rc;
        spin_lock_irqsave(&station->lock, flags);
        if (station->auth_count) {
            station->auth_read = (station->auth_read + 1) % IWL9000_AUTH_TX_SLOTS;
            --station->auth_count;
        }
        spin_unlock_irqrestore(&station->lock, flags);
    }
    return 0;
}

/** @brief Select the strongest AP matching the requested security policy.
 * @param station Exclusive worker. @return Zero or ENOENT/EACCES.
 */
static int station_select_peer(struct iwl9000_station *station)
{
    const struct iwl9000_scan *scan = &station->radio->scan;
    bool selected = false, incompatible = false;
    struct iwl9000_peer peer;
    for (unsigned i = 0; i < scan->count; ++i) {
        const struct iwl9000_bss *bss = &scan->results[i];
        if (!station_matches(&station->current.target, &bss->bss)) continue;
        if (iwl9000_security_match(&station->current.security, bss)) {
            incompatible = true;
            continue;
        }
        if (iwl9000_peer_parse(bss, &peer)) continue;
        peer.mfp = iwl9000_security_mfp(&station->current.security, bss);
        if (!selected || peer.bss.signal_mbm > station->peer.bss.signal_mbm) {
            station->peer = peer;
            station->selected_index = i;
            selected = true;
        }
    }
    return selected ? 0 : incompatible ? -EACCES : -ENOENT;
}

/** @brief Add the selected AP's resources and start the protected MLME deadline.
 * @param station Exclusive worker after discovery. @return Context/select errno.
 */
static int station_prepare_join(struct iwl9000_station *station)
{
    int rc = station_select_peer(station);
    if (rc) return station_connect_result(station, 1, false);
    station->phase = IWL9000_STATION_AUTH;
    station->response_pending = false;
    station->auth_sent = false;
    rc = iwl9000_context_open(&station->context, &station->peer);
    if (rc) return rc;
    station->deadline_us = station->transport->ops->now_us(station->transport->context) + 5000000;
    station->last_beacon_us = 0;
    return 0;
}

/** @brief Finish a user scan or advance a discovery scan to authentication.
 * @param station Exclusive worker. @return Event or command errno.
 */
static int station_scan_done(struct iwl9000_station *station)
{
    struct iwl9000_scan *scan = &station->radio->scan;
    if (scan->active || !scan->done) return 0;
    scan->done = false;
    if (station->current.command == NL80211_CMD_CONNECT) {
        if (scan->error) return station_connect_result(station, 1, scan->error == -ETIMEDOUT);
        return station_prepare_join(station);
    }
    if (!scan->error && !station->abort_scan) {
        for (unsigned int i = 0; i < scan->count; ++i) {
            struct cfg80211_bss *bss = iwl9000_inform_bss(station, &scan->results[i]);
            cfg80211_put_bss(station->netdev->ieee80211_ptr->wiphy, bss);
        }
    }
    station->phase = station->context.associated ? IWL9000_STATION_CONNECTED : IWL9000_STATION_IDLE;
    station_complete(station);
    iwl9000_scan_complete(station, scan->error != 0);
    return 0;
}

/** @brief Start a requested scan/join or cancel the former operation.
 * @param station Exclusive worker with one copied current request.
 * @return Zero or an event/transport errno. Scans admitted during SA Query
 * complete as aborted so the radio stays available for protected management.
 */
static int station_start_request(struct iwl9000_station *station)
{
    const struct iwl9000_mlme_request *request = &station->current;
    if (request->command == NL80211_CMD_CONNECT) {
        station->security = request->security;
        __builtin_memset(&station->peer, 0, sizeof(station->peer));
        __builtin_memset(&station->response, 0, sizeof(station->response));
        station->association_ie_length = 0;
    }
    if (request->command == NL80211_CMD_DISCONNECT) {
        int rc = iwl9000_scan_abort(&station->radio->scan);
        if (rc) return rc;
        if (station->radio->scan.active) return 0;
        if (station->context.associated) {
            uint16_t size;
            rc = iwl9000_mlme_disconnect(station->radio->nvm.mac, &station->peer,
                request->reason ? request->reason : 3, station->mpdu, sizeof(station->mpdu), &size);
            struct iwl9000_key *key = &station->keys.slots[IWL9000_KEY_PAIRWISE_SLOT];
            if (!rc && station->peer.mfp && key->installed) {
                rc = iwl9000_ccmp_encapsulate(key, station->mpdu, &size, sizeof(station->mpdu));
                if (!rc) rc = iwl9000_transport_transmit_ccmp(station->transport, station->context.queue,
                                                               station->mpdu, size, key->bytes);
            } else if (!rc) rc = iwl9000_transport_transmit(station->transport, station->context.queue,
                                                            station->mpdu, size);
            if (rc == -EAGAIN) return 0;
            if (rc) return rc;
        }
        rc = station_close_context(station);
        if (rc) return rc;
        iwl9000_scan_complete(station, true);
        cfg80211_disconnected(station->netdev, request->reason ? request->reason :
                              WLAN_REASON_DEAUTH_LEAVING, NULL, 0, true, GFP_KERNEL);
        station->phase = IWL9000_STATION_IDLE;
        station->response_pending = false;
        station->connection_token = 0;
        station_complete(station);
        return 0;
    }
    station->phase = IWL9000_STATION_SCAN;
    int rc = station->pmf.active || station->pmf.requested || station->pmf.response_pending ?
             -EBUSY : iwl9000_scan_start(&station->radio->scan, &request->target, request->token);
    if (!rc) return station_scan_done(station);
    if (iwl9000_transport_error(station->transport)) return rc;
    if (request->command == NL80211_CMD_CONNECT) return station_connect_result(station, 1, false);
    station->radio->scan.error = rc;
    station->radio->scan.done = true;
    return station_scan_done(station);
}

/** @brief Service authentication/association responses and current beacon timing.
 * @param station Exclusive worker. @return Zero or a transport/event errno.
 */
static int station_join_service(struct iwl9000_station *station)
{
    struct iwl9000_transport *transport = station->transport;
    uint64_t now = transport->ops->now_us(transport->context);
    if (station->context.time_event_error)
        return station_join_failed(station, 1, false);
    if (now >= station->deadline_us || station->context.time_event_ended)
        return station_join_failed(station, 1, true);
    if (station->phase == IWL9000_STATION_AUTH && station->security.akm_suite == IWL9000_AKM_SAE) {
        int rc = station_auth_service(station);
        if (rc || station->phase != IWL9000_STATION_AUTH) return rc;
    }
    if (station->response_pending) {
        struct iwl9000_mlme_response response = station->response;
        station->response_pending = false;
        if (response.type == IWL9000_MLME_DISCONNECTED || response.status)
            return station_join_failed(station, response.status, false);
        if (response.type == IWL9000_MLME_AUTHENTICATED) {
            uint16_t size;
            int rc = iwl9000_mlme_associate_secure(station->radio->nvm.mac, &station->peer,
                &station->security, station->mpdu, sizeof(station->mpdu), &size);
            if (!rc) {
                station->association_ie_length = size - 28;
                __builtin_memcpy(station->association_ies, station->mpdu + 28,
                                 station->association_ie_length);
            }
            if (!rc) rc = iwl9000_transport_transmit(transport, station->context.queue, station->mpdu, size);
            if (rc == -EAGAIN) {
                station->response = response;
                station->response_pending = true;
                return 0;
            }
            if (rc) return rc;
            station->phase = IWL9000_STATION_ASSOC;
        } else if (response.type == IWL9000_MLME_ASSOCIATED) {
            station->peer.aid = response.aid;
            station->peer.rates = response.rates;
            station->peer.basic_rates = response.basic_rates;
            station->phase = IWL9000_STATION_BEACON;
        }
    }
    if (station->phase == IWL9000_STATION_AUTH && station->context.time_event_started &&
        !station->auth_sent) {
        if (station->security.akm_suite == IWL9000_AKM_SAE) {
            uint64_t flags;
            spin_lock_irqsave(&station->lock, flags);
            bool active = !station->closing && station->mailbox.command != NL80211_CMD_DISCONNECT;
            if (active) {
                station->auth_peer = station->peer;
                station->auth_token = station->current.token;
            }
            spin_unlock_irqrestore(&station->lock, flags);
            if (!active) return 0;
            const struct iwl9000_scan_target *ap = &station->peer.bss.network;
            struct cfg80211_external_auth_params auth = {
                .action = NL80211_EXTERNAL_AUTH_START,
                .key_mgmt_suite = WLAN_AKM_SUITE_SAE,
                .ssid.ssid_len = ap->ssid_len,
            };
            __builtin_memcpy(auth.ssid.ssid, ap->ssid, ap->ssid_len);
            __builtin_memcpy(auth.bssid, ap->bssid, ETH_ALEN);
            int rc = cfg80211_external_auth_request(station->netdev, &auth, GFP_KERNEL);
            if (rc) return station_join_failed(station, WLAN_STATUS_UNSPECIFIED_FAILURE, false);
            station->auth_sent = true;
            return rc;
        }
        uint16_t size;
        int rc = iwl9000_mlme_authenticate(station->radio->nvm.mac, &station->peer,
                                            station->mpdu, sizeof(station->mpdu), &size);
        if (!rc) rc = iwl9000_transport_transmit(transport, station->context.queue, station->mpdu, size);
        if (rc == -EAGAIN) return 0;
        if (rc) return rc;
        station->auth_sent = true;
    }
    if (station->phase != IWL9000_STATION_BEACON || !station->peer.dtim_period ||
        !station->last_beacon_us) return 0;
    int rc = iwl9000_context_associate(&station->context, &station->peer);
    if (rc) return rc;
    return station_connect_result(station, 0, false);
}

/** @brief Move a bounded packet batch from the mailbox to the DMA TX ring.
 * @param station Exclusive connected worker. @return Zero or transport errno.
 */
static int station_transmit(struct iwl9000_station *station)
{
    for (unsigned budget = 0; budget < 16; ++budget) {
        uint64_t flags;
        spin_lock_irqsave(&station->lock, flags);
        if (!station->association || !station->tx_count) {
            spin_unlock_irqrestore(&station->lock, flags);
            return 0;
        }
        station->tx_scratch = station->transmit[station->tx_read];
        bool stale = station->tx_scratch.association != station->association;
        if (stale) {
            station->tx_read = (station->tx_read + 1) % IWL9000_STATION_SLOTS;
            --station->tx_count;
        }
        spin_unlock_irqrestore(&station->lock, flags);
        if (stale) continue;
        struct iwl9000_key *key = &station->keys.slots[IWL9000_KEY_PAIRWISE_SLOT];
        bool eapol = station_eapol(station->tx_scratch.bytes, station->tx_scratch.size,
                                   station->peer.bss.network.bssid, false);
        bool plaintext = eapol &&
            (station->security.flags & IWL9000_CONNECT_CONTROL_PORT_NO_ENCRYPT);
        if (station->security.wpa_versions && !key->installed && !eapol) {
            spin_lock_irqsave(&station->lock, flags);
            station->tx_read = (station->tx_read + 1) % IWL9000_STATION_SLOTS;
            --station->tx_count;
            ++station->dropped_frames;
            spin_unlock_irqrestore(&station->lock, flags);
            continue;
        }
        uint16_t size;
        int rc = iwl9000_ethernet_encapsulate(station->radio->nvm.mac, station->peer.bss.network.bssid,
            station->tx_scratch.bytes, station->tx_scratch.size, station->mpdu, sizeof(station->mpdu), &size);
        if (!rc && key->installed && !plaintext) {
            rc = iwl9000_ccmp_encapsulate(key, station->mpdu, &size, sizeof(station->mpdu));
            if (!rc) rc = iwl9000_transport_transmit_ccmp(station->transport,
                station->context.queue, station->mpdu, size, key->bytes);
        } else if (!rc)
            rc = iwl9000_transport_transmit(station->transport, station->context.queue, station->mpdu, size);
        if (rc == -EAGAIN) return 0;
        if (rc) return rc;
        spin_lock_irqsave(&station->lock, flags);
        station->tx_read = (station->tx_read + 1) % IWL9000_STATION_SLOTS;
        --station->tx_count;
        spin_unlock_irqrestore(&station->lock, flags);
    }
    return 0;
}

/** @brief Retire an AP-initiated disconnect, including an in-flight user scan.
 * @param station Exclusive worker with the checked deauthentication response.
 * @return Zero while an abort drains or after both scan and link completions,
 * otherwise a transport/context/event errno. Carrier was revoked by RX.
 */
static int station_peer_disconnected(struct iwl9000_station *station)
{
    int rc = iwl9000_scan_abort(&station->radio->scan);
    if (rc || station->radio->scan.active) return rc;
    rc = station_close_context(station);
    if (rc) return rc;
    if (station->current.command == NL80211_CMD_TRIGGER_SCAN) {
        iwl9000_scan_complete(station, true);
        station_complete(station);
    }
    cfg80211_disconnected(station->netdev, station->response.reason, NULL, 0, false, GFP_KERNEL);
    station->connection_token = 0;
    station->response_pending = false;
    station->radio->scan.done = false;
    station->phase = IWL9000_STATION_IDLE;
    return 0;
}

/** @copydoc iwl9000_station_service */
int iwl9000_station_service(struct iwl9000_station *station)
{
    if (!station || !station->attached) return -EINVAL;
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    bool closing = station->closing;
    bool requested = station->mailbox.command != 0;
    if (requested) {
        station->current = station->mailbox;
        __builtin_memset(&station->mailbox, 0, sizeof(station->mailbox));
    }
    spin_unlock_irqrestore(&station->lock, flags);
    if (closing) return -ECANCELED;
    int rc = iwl9000_transport_receive(station->transport, 32);
    if (rc >= 0) rc = iwl9000_scan_check_timeout(&station->radio->scan);
    if (!rc && (station->pmf.requested || station->pmf.active || station->pmf.response_pending) &&
        station->context.associated && station->radio->scan.active)
        rc = iwl9000_scan_abort(&station->radio->scan);
    if (!rc && station->context.associated && station->response_pending &&
        station->response.type == IWL9000_MLME_DISCONNECTED &&
        station->current.command != NL80211_CMD_DISCONNECT) {
        rc = station_peer_disconnected(station);
        if (!rc && station->radio->scan.active) {
            iwl9000_transport_interrupt_arm(station->transport);
            return 0;
        }
    }
    if (!rc && station->radio->scan.regulatory_pending) {
        uint64_t association = station_carrier(station, 0);
        if (association) {
            cfg80211_disconnected(station->netdev, WLAN_REASON_DEAUTH_LEAVING, NULL, 0,
                                  true, GFP_KERNEL);
        }
        if (!rc && station->context.phy_active) rc = station_close_context(station);
        if (!rc) rc = iwl9000_scan_refresh_regulatory(&station->radio->scan);
        if (rc == -EINPROGRESS || rc == -EAGAIN) return 0;
        if (!rc && !station->current.command) station->phase = IWL9000_STATION_IDLE;
        if (!rc && station->current.command == NL80211_CMD_CONNECT)
            rc = station_connect_result(station, 1, false);
    }
    if (!rc && station->abort_scan && station->current.command == NL80211_CMD_TRIGGER_SCAN) {
        if (station->radio->scan.active) rc = iwl9000_scan_abort(&station->radio->scan);
        if (!rc && !station->radio->scan.active) {
            station->radio->scan.done = false;
            station_complete(station);
            station->phase = station->context.associated ? IWL9000_STATION_CONNECTED :
                                                          IWL9000_STATION_IDLE;
            iwl9000_scan_complete(station, true);
        }
    }
    if (!rc && station->current.command &&
        (requested || station->current.command == NL80211_CMD_DISCONNECT))
        rc = station_start_request(station);
    if (!rc && station->phase == IWL9000_STATION_SCAN) rc = station_scan_done(station);
    if (!rc && station->phase >= IWL9000_STATION_AUTH && station->phase <= IWL9000_STATION_BEACON)
        rc = station_join_service(station);
    if (!rc && station->context.associated && station->peer.mfp &&
        station->keys.slots[IWL9000_KEY_PAIRWISE_SLOT].installed) {
        rc = iwl9000_pmf_service(&station->pmf, &station->keys, &station->context,
            station->transport->ops->now_us(station->transport->context), !station->radio->scan.active);
        if (rc == -ETIMEDOUT && !iwl9000_transport_error(station->transport)) {
            station->response.type = IWL9000_MLME_DISCONNECTED;
            station->response.reason = 2;
            station->response_pending = true;
            station_carrier(station, 0);
            rc = 0;
        }
    }
    if (!rc && station->phase == IWL9000_STATION_CONNECTED) {
        uint64_t now = station->transport->ops->now_us(station->transport->context);
        uint64_t beacon_timeout = (uint64_t)station->peer.bss.beacon_interval * 1024 * 10;
        if (beacon_timeout < 1000000) beacon_timeout = 1000000;
        if (station->response_pending || now - station->last_beacon_us >= beacon_timeout) {
            u16 reason = station->response_pending ? station->response.reason : 4;
            station_carrier(station, 0);
            rc = station_close_context(station);
            station->response_pending = false;
            station->connection_token = 0;
            station->phase = IWL9000_STATION_IDLE;
            if (!rc) cfg80211_disconnected(station->netdev, reason, NULL, 0, false, GFP_KERNEL);
        } else rc = station_transmit(station);
    }
    if (!rc) {
        iwl9000_transport_interrupt_arm(station->transport);
        return 0;
    }
    uint64_t association = station->connection_token;
    station_carrier(station, 0);
    spin_lock_irqsave(&station->lock, flags);
    station->online = false;
    station_auth_reset(station);
    spin_unlock_irqrestore(&station->lock, flags);
    station->connection_token = 0;
    if (station->current.command == NL80211_CMD_CONNECT) (void)station_connect_result(station, 1, rc == -ETIMEDOUT);
    else if (station->current.command) {
        if (station->current.command == NL80211_CMD_DISCONNECT) association = 1;
        station_complete(station);
    }
    iwl9000_scan_complete(station, true);
    if (association)
        cfg80211_disconnected(station->netdev, WLAN_REASON_DEAUTH_LEAVING, NULL, 0, true, GFP_KERNEL);
    station->phase = IWL9000_STATION_FAILED;
    return iwl9000_transport_fail(station->transport, rc);
}

/** @copydoc iwl9000_station_restart */
int iwl9000_station_restart(struct iwl9000_station *station, void *scratch,
                             uint32_t capacity, bool aspm_l1)
{
    if (!station || !station->transport || !scratch || capacity < IWL9000_NVM_SECTION_MAX)
        return -EINVAL;
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    bool closing = station->closing;
    station->online = false;
    spin_unlock_irqrestore(&station->lock, flags);
    if (closing) return -ECANCELED;
    station_carrier(station, 0);
    station->phase = IWL9000_STATION_FAILED;
    int rc = iwl9000_transport_stop(station->transport);
    if (rc) return rc;
    iwl9000_station_detach(station);
    __builtin_memset(&station->context, 0, sizeof(station->context));
    rc = iwl9000_radio_initialize(station->radio, station->transport, station->firmware,
                                    scratch, capacity, aspm_l1);
    if (!rc) {
        uint64_t mask = 0;
        for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i)
            if (station->radio->nvm.channels[i].enabled) mask |= UINT64_C(1) << i;
        if (mask != station->channel_mask ||
            __builtin_memcmp(station->mac, station->radio->nvm.mac, sizeof(station->mac)))
            rc = iwl9000_transport_fail(station->transport, -ENODEV);
    }
    if (!rc) rc = iwl9000_context_initialize(&station->context, station->transport,
        station->firmware, &station->radio->nvm, &station->radio->regulatory);
    if (rc) return rc;
    station->previous = station->transport->notification;
    station->previous_context = station->transport->notification_context;
    station->transport->notification = station_notification;
    station->transport->notification_context = station;
    station->response_pending = station->auth_sent = false;
    __builtin_memset(&station->peer, 0, sizeof(station->peer));
    station->attached = true;
    station->phase = IWL9000_STATION_IDLE;
    spin_lock_irqsave(&station->lock, flags);
    station->online = !station->closing;
    closing = station->closing;
    spin_unlock_irqrestore(&station->lock, flags);
    if (closing) return -ECANCELED;
    return 0;
}

/** @copydoc iwl9000_station_send */
int iwl9000_station_send(struct iwl9000_station *station, const void *frame, uint32_t size)
{
    if (!station || !frame || size < 14 || size > IWL9000_ETHERNET_MAX) return -EINVAL;
    const uint8_t *bytes = frame;
    static const uint8_t empty[6];
    if (!__builtin_memcmp(bytes, empty, 6) || __builtin_memcmp(bytes + 6, station->mac, 6))
        return -EINVAL;
    uint16_t protocol = (uint16_t)bytes[12] << 8 | bytes[13];
    if (protocol < 0x600 && (protocol > 1500 || protocol > size - 14)) return -EINVAL;
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    int rc = 0;
    if (station->closing || !station->association) rc = -ENETDOWN;
    else if (station->tx_count == IWL9000_STATION_SLOTS) rc = -ENOBUFS;
    else {
        unsigned index = (station->tx_read + station->tx_count) % IWL9000_STATION_SLOTS;
        struct iwl9000_station_frame *packet = &station->transmit[index];
        packet->association = station->association;
        packet->size = size;
        __builtin_memcpy(packet->bytes, frame, size);
        ++station->tx_count;
    }
    spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @copydoc iwl9000_station_receive */
int iwl9000_station_receive(struct iwl9000_station *station, void *frame,
                             uint32_t capacity, uint32_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!station || !frame || !out_size) return -EINVAL;
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    int rc = 0;
    while (station->rx_count) {
        const struct iwl9000_station_frame *packet = &station->receive[station->rx_read];
        if (station->association && packet->association == station->association) {
            if (packet->size > capacity) {
                rc = -EMSGSIZE;
                break;
            }
            __builtin_memcpy(frame, packet->bytes, packet->size);
            *out_size = packet->size;
            rc = 1;
        }
        station->rx_read = (station->rx_read + 1) % IWL9000_STATION_SLOTS;
        --station->rx_count;
        if (rc) break;
    }
    spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @copydoc iwl9000_station_ready */
bool iwl9000_station_ready(struct iwl9000_station *station)
{
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    bool ready = station->association && !station->closing;
    spin_unlock_irqrestore(&station->lock, flags);
    return ready;
}

/** @copydoc iwl9000_station_cancel */
void iwl9000_station_cancel(struct iwl9000_station *station)
{
    if (!station || !station->transport) return;
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    station->closing = true;
    station->online = false;
    station->association = 0;
    station_auth_reset(station);
    spin_unlock_irqrestore(&station->lock, flags);
}

/** @copydoc iwl9000_station_detach */
void iwl9000_station_detach(struct iwl9000_station *station)
{
    if (!station || !station->transport) return;
    struct iwl9000_transport *transport = station->transport;
    if (transport->notification == station_notification && transport->notification_context == station) {
        transport->notification = station->previous;
        transport->notification_context = station->previous_context;
    }
    iwl9000_context_detach(&station->context);
    uint64_t flags;
    spin_lock_irqsave(&station->lock, flags);
    station_auth_reset(station);
    spin_unlock_irqrestore(&station->lock, flags);
    memzero_explicit(&station->keys, sizeof(station->keys));
    __builtin_memset(&station->pmf, 0, sizeof(station->pmf));
    station->attached = false;
}
