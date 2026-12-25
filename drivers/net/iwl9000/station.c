/* SPDX-License-Identifier: Apache-2.0 */
#include "station.h"
#include "data.h"
#include "security.h"
#include "auth.h"
#include "transport_internal.h"

_Static_assert(IWL9000_BSS_IE_MAX == NET_WLAN_IE_MAX, "complete BSS IE capacity");

/** @brief Check the selected peer against a binary request filter.
 * @param target Optional SSID/BSSID/channel filter. @param bss Copied BSS.
 * @return True when every specified selector matches.
 */
static bool station_matches(const struct net_wlan_target *target, const struct net_wlan_bss *bss)
{
    static const uint8_t empty[6];
    return (!target->frequency || target->frequency == bss->network.frequency) &&
           (!target->ssid_len || (target->ssid_len == bss->network.ssid_len &&
            !__builtin_memcmp(target->ssid, bss->network.ssid, target->ssid_len))) &&
           (!__builtin_memcmp(target->bssid, empty, 6) ||
            !__builtin_memcmp(target->bssid, bss->network.bssid, 6));
}

/** @brief Append one worker-produced control event without losing older events.
 * @param station Exclusive worker. @param event Required copied event.
 * @param bss Optional complete BSS IEs copied in the same publication.
 * CONNECT_RESULT instead copies the exact association response/request IEs.
 * @return Zero or ENOBUFS. Admission reserves room for a complete BSS batch.
 */
static int station_event(struct iwl9000_station *station, const struct net_wlan_event *event,
                           const struct iwl9000_bss *bss)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    if (station->event_count == IWL9000_STATION_SLOTS ||
        (event->type == NET_WLAN_MGMT_RECEIVED &&
         station->event_count >= IWL9000_STATION_SLOTS - 3)) {
        kernel_spin_unlock_irqrestore(&station->lock, flags);
        return -ENOBUFS;
    }
    unsigned index = (station->event_read + station->event_count) % IWL9000_STATION_SLOTS;
    station->events[index] = *event;
    struct net_wlan_ies *ies = &station->event_ies[index];
    ies->length = bss ? bss->ie_size : 0;
    ies->request_length = 0;
    if (bss) __builtin_memcpy(ies->bytes, bss->ies, bss->ie_size);
    if (event->type == NET_WLAN_CONNECT_RESULT &&
        station->response.type == IWL9000_MLME_ASSOCIATED) {
        ies->length = station->response.ie_length;
        ies->request_length = station->association_ie_length;
        __builtin_memcpy(ies->bytes, station->response.ies, ies->length);
        __builtin_memcpy(ies->bytes + ies->length, station->association_ies, ies->request_length);
    }
    ++station->event_count;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return 0;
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
    kernel_spin_lock_irqsave(&station->lock, &flags);
    if (station->closing || station->mailbox.command == NET_WLAN_DISCONNECT) token = 0;
    uint64_t previous = station->association;
    station->association = token;
    if (token) __builtin_memcpy(station->associated_bssid, station->peer.bss.network.bssid, 6);
    else __builtin_memset(station->associated_bssid, 0, 6);
    station->tx_read = station->tx_count = station->rx_read = station->rx_count = 0;
    station->receive_sequence_valid = 0;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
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
            station->bss_scratch.ie_size = (uint16_t)size;
            const struct net_wlan_event received = {
                .token = station->current.token, .type = NET_WLAN_MGMT_RECEIVED,
                .bss = station->peer.bss,
            };
            rc = station_event(station, &received, &station->bss_scratch);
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
    kernel_spin_lock_irqsave(&station->lock, &flags);
    if (station->association && station->rx_count < IWL9000_STATION_SLOTS) {
        unsigned index = (station->rx_read + station->rx_count) % IWL9000_STATION_SLOTS;
        struct iwl9000_station_frame *packet = &station->receive[index];
        packet->association = station->association;
        packet->size = size;
        __builtin_memcpy(packet->bytes, station->ethernet, size);
        ++station->rx_count;
    } else ++station->dropped_frames;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return 0;
}

/** @brief Retire keys only after the AP resources and their TX have drained.
 * @param station Exclusive worker. @return Context teardown errno.
 */
static int station_close_context(struct iwl9000_station *station)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    station_auth_reset(station);
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    int rc = iwl9000_context_close(&station->context);
    if (!rc) {
        iwl9000_key_erase(&station->keys, sizeof(station->keys));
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
    kernel_spin_init(&station->lock);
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
int iwl9000_station_submit(struct iwl9000_station *station, const struct net_wlan_request *request)
{
    if (!station || !request || !request->token || request->reserved || request->target.reserved ||
        request->target.ssid_len > NET_WLAN_SSID_MAX || (request->target.bssid[0] & 1u) ||
        (request->command != NET_WLAN_SCAN && request->command != NET_WLAN_CONNECT &&
         request->command != NET_WLAN_DISCONNECT) ||
        (request->command == NET_WLAN_CONNECT && !request->target.ssid_len)) return -EINVAL;
    if (request->command == NET_WLAN_CONNECT) {
        int rc = iwl9000_security_validate(&request->security);
        if (rc) return rc;
        if (request->security.wpa_versions && !iwl9000_firmware_key_version(station->firmware))
            return -EOPNOTSUPP;
        if (request->security.mfp && !(station->firmware->flags & IWM_UCODE_TLV_FLAGS_MFP))
            return -EOPNOTSUPP;
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    int rc = 0;
    if (station->closing || !station->online)
        rc = -ENETDOWN;
    else if (request->command == NET_WLAN_CONNECT && station->association)
        rc = -EALREADY;
    else if (request->command != NET_WLAN_DISCONNECT &&
             (station->mailbox.command || station->current.command ||
              station->event_count > IWL9000_STATION_SLOTS - NET_WLAN_BSS_MAX -
                                     (station->key_mailbox.token ? 3u : 2u)))
        rc = -EBUSY;
    else {
        if (request->command == NET_WLAN_DISCONNECT) {
            station->association = 0;
            station_auth_reset(station);
        }
        station->mailbox = *request;
    }
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @copydoc iwl9000_station_key */
int iwl9000_station_key(struct iwl9000_station *station,
                          const struct net_wlan_key_request *request)
{
    if (!station || !request || !request->token || !request->association ||
        request->pairwise > 1 || request->index > 5 ||
        (request->pairwise && request->index) ||
        (request->sequence_length && request->sequence_length != 6)) return -EINVAL;
    int validation = iwl9000_key_validate(request);
    if (validation) return validation;
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    int rc = 0;
    if (station->closing || !station->online) rc = -ENETDOWN;
    else if (!station->association || request->association != station->association) rc = -ENOTCONN;
    else if (station->key_mailbox.token ||
             station->event_count > IWL9000_STATION_SLOTS - NET_WLAN_BSS_MAX - 4)
        rc = -EBUSY;
    else if (request->pairwise &&
             __builtin_memcmp(request->peer, station->associated_bssid, 6)) rc = -ENOENT;
    else station->key_mailbox = *request;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @copydoc iwl9000_station_auth */
int iwl9000_station_auth(struct iwl9000_station *station,
                           const struct net_wlan_auth_request *request)
{
    if (!station || !request || !request->token ||
        (request->operation != NET_WLAN_AUTH_STATUS &&
         request->operation != NET_WLAN_AUTH_TRANSMIT)) return -EINVAL;
    if (request->operation == NET_WLAN_AUTH_STATUS &&
        (request->frame || request->length || request->frequency || request->no_ack ||
         (request->status && request->has_pmkid))) return -EINVAL;
    if (request->operation == NET_WLAN_AUTH_TRANSMIT &&
        (!request->frame || !request->no_ack || request->status || request->has_pmkid))
        return -EOPNOTSUPP;
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    int rc = 0;
    if (station->closing || !station->online) rc = -ENETDOWN;
    else if (station->auth_token != request->token || station->auth_status_pending)
        rc = -ENOTCONN;
    else if (request->operation == NET_WLAN_AUTH_STATUS) {
        station->auth_status = request->status;
        station->auth_has_pmkid = request->has_pmkid;
        __builtin_memcpy(station->auth_pmkid, request->pmkid, sizeof(station->auth_pmkid));
        station->auth_status_pending = true;
    } else if (request->frequency && request->frequency != station->auth_peer.bss.network.frequency)
        rc = -EINVAL;
    else if (station->auth_count == IWL9000_AUTH_TX_SLOTS) rc = -ENOBUFS;
    else {
        rc = iwl9000_auth_validate(station->mac, &station->auth_peer,
                                     request->frame, request->length, false);
        if (!rc) {
            unsigned index = (station->auth_read + station->auth_count) % IWL9000_AUTH_TX_SLOTS;
            station->auth_frames[index].length = request->length;
            __builtin_memcpy(station->auth_frames[index].bytes, request->frame, request->length);
            ++station->auth_count;
        }
    }
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @brief Complete one admitted key on the worker and erase its mailbox.
 * @param station Exclusive worker. @param error Preexisting transport error, or zero.
 * @return Event error or current fatal transport error. A canceled association
 * receives ENOTCONN without applying its key to a later AP.
 */
static int station_key_service(struct iwl9000_station *station, int error)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    struct net_wlan_key_request request = station->key_mailbox;
    bool current = !station->closing && station->association == request.association;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    if (!request.token) return 0;
    if (!error) error = current ? iwl9000_key_update(&station->keys, &station->context, &request) : -ENOTCONN;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    if (!error && (station->closing || station->association != request.association)) error = -ENOTCONN;
    iwl9000_key_erase(&station->key_mailbox, sizeof(station->key_mailbox));
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    const struct net_wlan_event event = {
        .token = request.token, .type = NET_WLAN_KEY_RESULT, .error = error,
    };
    iwl9000_key_erase(&request, sizeof(request));
    int rc = station_event(station, &event, NULL);
    return rc ? rc : iwl9000_transport_error(station->transport);
}

/** @brief Clear the worker's current command under mailbox ownership.
 * @param station Exclusive worker. Concurrent submit can observe completion.
 */
static void station_complete(struct iwl9000_station *station)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    station_auth_reset(station);
    __builtin_memset(&station->current, 0, sizeof(station->current));
    kernel_spin_unlock_irqrestore(&station->lock, flags);
}

/** @brief Finish the current connection after success, rejection or timeout.
 * @param station Exclusive worker. @param status IEEE result status.
 * @param timeout Whether a driver deadline expired. @return Event queue errno.
 */
static int station_connect_result(struct iwl9000_station *station, uint16_t status, bool timeout)
{
    struct net_wlan_event event = {
        .token = station->current.token, .type = NET_WLAN_CONNECT_RESULT,
        .status = status, .timed_out = timeout,
        .bss = station->peer.bss,
    };
    if (!event.bss.network.frequency) event.bss.network = station->current.target;
    if (!status) {
        const struct net_wlan_event discovered = {
            .token = event.token, .type = NET_WLAN_SCAN_BSS, .bss = station->peer.bss,
        };
        int rc = station_event(station, &discovered,
            &station->radio->scan.results[station->selected_index]);
        if (rc) return rc;
    }
    station_carrier(station, status ? 0 : event.token);
    station->connection_token = status ? 0 : event.token;
    station->phase = status ? IWL9000_STATION_IDLE : IWL9000_STATION_CONNECTED;
    station_complete(station);
    return station_event(station, &event, NULL);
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
        kernel_spin_lock_irqsave(&station->lock, &flags);
        if (!station->auth_token) {
            kernel_spin_unlock_irqrestore(&station->lock, flags);
            return 0;
        }
        if (!station->auth_count) {
            if (!station->auth_status_pending) {
                kernel_spin_unlock_irqrestore(&station->lock, flags);
                return 0;
            }
            uint16_t status = station->auth_status;
            bool has_pmkid = station->auth_has_pmkid;
            uint8_t pmkid[16];
            __builtin_memcpy(pmkid, station->auth_pmkid, sizeof(pmkid));
            station_auth_reset(station);
            kernel_spin_unlock_irqrestore(&station->lock, flags);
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
        kernel_spin_unlock_irqrestore(&station->lock, flags);
        int rc = iwl9000_transport_transmit(station->transport, station->context.queue,
                                              station->mpdu, size);
        if (rc == -EAGAIN) return 0;
        if (rc) return rc;
        kernel_spin_lock_irqsave(&station->lock, &flags);
        if (station->auth_count) {
            station->auth_read = (station->auth_read + 1) % IWL9000_AUTH_TX_SLOTS;
            --station->auth_count;
        }
        kernel_spin_unlock_irqrestore(&station->lock, flags);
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
    if (station->current.command == NET_WLAN_CONNECT) {
        if (scan->error) return station_connect_result(station, 1, scan->error == -ETIMEDOUT);
        return station_prepare_join(station);
    }
    struct net_wlan_event event = {.token = station->current.token, .type = NET_WLAN_SCAN_BSS};
    int rc = 0;
    for (unsigned i = 0; !rc && !scan->error && i < scan->count; ++i) {
        event.bss = scan->results[i].bss;
        rc = station_event(station, &event, &scan->results[i]);
    }
    if (rc) return rc;
    event.type = NET_WLAN_SCAN_DONE;
    event.status = scan->error ? 1 : 0;
    event.timed_out = scan->error == -ETIMEDOUT;
    station->phase = station->context.associated ? IWL9000_STATION_CONNECTED : IWL9000_STATION_IDLE;
    station_complete(station);
    return station_event(station, &event, NULL);
}

/** @brief Start a requested scan/join or cancel the former operation.
 * @param station Exclusive worker with one copied current request.
 * @return Zero or an event/transport errno. Scans admitted during SA Query
 * complete as aborted so the radio stays available for protected management.
 */
static int station_start_request(struct iwl9000_station *station)
{
    const struct net_wlan_request *request = &station->current;
    if (request->command == NET_WLAN_CONNECT) {
        station->security = request->security;
        __builtin_memset(&station->peer, 0, sizeof(station->peer));
        __builtin_memset(&station->response, 0, sizeof(station->response));
        station->association_ie_length = 0;
    }
    if (request->command == NET_WLAN_DISCONNECT) {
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
        struct net_wlan_event event = {
            .token = request->token, .type = NET_WLAN_LINK_LOST,
            .reason = request->reason ? request->reason : 3, .bss = station->peer.bss,
        };
        station->phase = IWL9000_STATION_IDLE;
        station->response_pending = false;
        station->connection_token = 0;
        station_complete(station);
        return station_event(station, &event, NULL);
    }
    station->phase = IWL9000_STATION_SCAN;
    int rc = station->pmf.active || station->pmf.requested || station->pmf.response_pending ?
             -EBUSY : iwl9000_scan_start(&station->radio->scan, &request->target, request->token);
    if (!rc) return station_scan_done(station);
    if (iwl9000_transport_error(station->transport)) return rc;
    if (request->command == NET_WLAN_CONNECT) return station_connect_result(station, 1, false);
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
            kernel_spin_lock_irqsave(&station->lock, &flags);
            bool active = !station->closing && station->mailbox.command != NET_WLAN_DISCONNECT;
            if (active) {
                station->auth_peer = station->peer;
                station->auth_token = station->current.token;
            }
            kernel_spin_unlock_irqrestore(&station->lock, flags);
            if (!active) return 0;
            const struct net_wlan_event start = {
                .token = station->current.token, .type = NET_WLAN_EXTERNAL_AUTH_START,
                .bss = station->peer.bss,
            };
            int rc = station_event(station, &start, NULL);
            if (!rc) station->auth_sent = true;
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
        kernel_spin_lock_irqsave(&station->lock, &flags);
        if (!station->association || !station->tx_count) {
            kernel_spin_unlock_irqrestore(&station->lock, flags);
            return 0;
        }
        station->tx_scratch = station->transmit[station->tx_read];
        bool stale = station->tx_scratch.association != station->association;
        if (stale) {
            station->tx_read = (station->tx_read + 1) % IWL9000_STATION_SLOTS;
            --station->tx_count;
        }
        kernel_spin_unlock_irqrestore(&station->lock, flags);
        if (stale) continue;
        struct iwl9000_key *key = &station->keys.slots[IWL9000_KEY_PAIRWISE_SLOT];
        bool eapol = station_eapol(station->tx_scratch.bytes, station->tx_scratch.size,
                                   station->peer.bss.network.bssid, false);
        bool plaintext = eapol &&
            (station->security.flags & NET_WLAN_CONNECT_CONTROL_PORT_NO_ENCRYPT);
        if (station->security.wpa_versions && !key->installed && !eapol) {
            kernel_spin_lock_irqsave(&station->lock, &flags);
            station->tx_read = (station->tx_read + 1) % IWL9000_STATION_SLOTS;
            --station->tx_count;
            ++station->dropped_frames;
            kernel_spin_unlock_irqrestore(&station->lock, flags);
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
        kernel_spin_lock_irqsave(&station->lock, &flags);
        station->tx_read = (station->tx_read + 1) % IWL9000_STATION_SLOTS;
        --station->tx_count;
        kernel_spin_unlock_irqrestore(&station->lock, flags);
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
    if (station->current.command == NET_WLAN_SCAN) {
        const struct net_wlan_event scan = {
            .token = station->current.token, .type = NET_WLAN_SCAN_DONE, .status = 1,
        };
        rc = station_event(station, &scan, NULL);
        if (rc) return rc;
        station_complete(station);
    }
    const struct net_wlan_event lost = {
        .token = station->connection_token, .type = NET_WLAN_LINK_LOST,
        .reason = station->response.reason, .bss = station->peer.bss,
    };
    station->connection_token = 0;
    station->response_pending = false;
    station->radio->scan.done = false;
    station->phase = IWL9000_STATION_IDLE;
    return station_event(station, &lost, NULL);
}

/** @copydoc iwl9000_station_service */
int iwl9000_station_service(struct iwl9000_station *station)
{
    if (!station || !station->attached) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    bool closing = station->closing;
    bool requested = station->mailbox.command != 0;
    if (requested) {
        station->current = station->mailbox;
        __builtin_memset(&station->mailbox, 0, sizeof(station->mailbox));
    }
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    if (closing) return -ECANCELED;
    int rc = iwl9000_transport_receive(station->transport, 32);
    if (rc >= 0) rc = iwl9000_scan_check_timeout(&station->radio->scan);
    if (!rc && (station->pmf.requested || station->pmf.active || station->pmf.response_pending) &&
        station->context.associated && station->radio->scan.active)
        rc = iwl9000_scan_abort(&station->radio->scan);
    if (!rc && station->context.associated && station->response_pending &&
        station->response.type == IWL9000_MLME_DISCONNECTED &&
        station->current.command != NET_WLAN_DISCONNECT) {
        rc = station_peer_disconnected(station);
        if (!rc && station->radio->scan.active) {
            iwl9000_transport_interrupt_arm(station->transport);
            return 0;
        }
    }
    if (!rc && station->radio->scan.regulatory_pending) {
        uint64_t association = station_carrier(station, 0);
        if (association) {
            const struct net_wlan_event lost = {
                .token = association, .type = NET_WLAN_LINK_LOST, .reason = 3, .bss = station->peer.bss,
            };
            rc = station_event(station, &lost, NULL);
        }
        if (!rc && station->context.phy_active) rc = station_close_context(station);
        if (!rc) rc = iwl9000_scan_refresh_regulatory(&station->radio->scan);
        if (rc == -EINPROGRESS || rc == -EAGAIN) return 0;
        if (!rc && !station->current.command) station->phase = IWL9000_STATION_IDLE;
        if (!rc && station->current.command == NET_WLAN_CONNECT)
            rc = station_connect_result(station, 1, false);
    }
    if (!rc && station->current.command &&
        (requested || station->current.command == NET_WLAN_DISCONNECT))
        rc = station_start_request(station);
    if (!rc && station->phase == IWL9000_STATION_SCAN) rc = station_scan_done(station);
    if (!rc && station->phase >= IWL9000_STATION_AUTH && station->phase <= IWL9000_STATION_BEACON)
        rc = station_join_service(station);
    if (!rc) rc = station_key_service(station, 0);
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
            struct net_wlan_event lost = {
            .token = station->connection_token, .type = NET_WLAN_LINK_LOST, .bss = station->peer.bss,
                .reason = station->response_pending ? station->response.reason : 4,
            };
            station_carrier(station, 0);
            rc = station_close_context(station);
            station->response_pending = false;
            station->connection_token = 0;
            station->phase = IWL9000_STATION_IDLE;
            if (!rc) rc = station_event(station, &lost, NULL);
        } else rc = station_transmit(station);
    }
    if (!rc) {
        iwl9000_transport_interrupt_arm(station->transport);
        return 0;
    }
    uint64_t association = station->connection_token;
    (void)station_key_service(station, rc);
    station_carrier(station, 0);
    kernel_spin_lock_irqsave(&station->lock, &flags);
    station->online = false;
    station_auth_reset(station);
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    station->connection_token = 0;
    if (station->current.command == NET_WLAN_CONNECT) (void)station_connect_result(station, 1, rc == -ETIMEDOUT);
    else if (station->current.command) {
        const struct net_wlan_event event = {
            .token = station->current.token,
            .type = station->current.command == NET_WLAN_SCAN ? NET_WLAN_SCAN_DONE : NET_WLAN_LINK_LOST,
            .status = 1, .reason = 3, .timed_out = rc == -ETIMEDOUT,
        };
        (void)station_event(station, &event, NULL);
        station_complete(station);
    }
    if (association) {
        const struct net_wlan_event event = {
            .token = association, .type = NET_WLAN_LINK_LOST, .reason = 3, .bss = station->peer.bss,
        };
        (void)station_event(station, &event, NULL);
    }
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
    kernel_spin_lock_irqsave(&station->lock, &flags);
    bool closing = station->closing;
    station->online = false;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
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
    kernel_spin_lock_irqsave(&station->lock, &flags);
    station->online = !station->closing;
    closing = station->closing;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    if (closing) return -ECANCELED;
    return 0;
}

/** @copydoc iwl9000_station_poll */
int iwl9000_station_poll(struct iwl9000_station *station, struct net_wlan_event *out)
{
    return iwl9000_station_poll_info(station, out, NULL);
}

/** @copydoc iwl9000_station_poll_info */
int iwl9000_station_poll_info(struct iwl9000_station *station, struct net_wlan_event *out,
                               struct net_wlan_ies *ies)
{
    if (ies) ies->length = ies->request_length = 0;
    if (!station || !out) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    bool present = station->event_count != 0;
    if (present) {
        *out = station->events[station->event_read];
        if (ies) {
            const struct net_wlan_ies *source = &station->event_ies[station->event_read];
            ies->length = source->length;
            ies->request_length = source->request_length;
            __builtin_memcpy(ies->bytes, source->bytes, source->length + source->request_length);
        }
        station->event_read = (station->event_read + 1) % IWL9000_STATION_SLOTS;
        --station->event_count;
    }
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return present ? 1 : 0;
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
    kernel_spin_lock_irqsave(&station->lock, &flags);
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
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @copydoc iwl9000_station_receive */
int iwl9000_station_receive(struct iwl9000_station *station, void *frame,
                             uint32_t capacity, uint32_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!station || !frame || !out_size) return -EINVAL;
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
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
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return rc;
}

/** @copydoc iwl9000_station_ready */
bool iwl9000_station_ready(struct iwl9000_station *station)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    bool ready = station->association && !station->closing;
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    return ready;
}

/** @copydoc iwl9000_station_cancel */
void iwl9000_station_cancel(struct iwl9000_station *station)
{
    if (!station || !station->transport) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&station->lock, &flags);
    station->closing = true;
    station->online = false;
    station->association = 0;
    station_auth_reset(station);
    kernel_spin_unlock_irqrestore(&station->lock, flags);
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
    kernel_spin_lock_irqsave(&station->lock, &flags);
    station_auth_reset(station);
    kernel_spin_unlock_irqrestore(&station->lock, flags);
    iwl9000_key_erase(&station->keys, sizeof(station->keys));
    __builtin_memset(&station->pmf, 0, sizeof(station->pmf));
    iwl9000_key_erase(&station->key_mailbox, sizeof(station->key_mailbox));
    station->attached = false;
}
