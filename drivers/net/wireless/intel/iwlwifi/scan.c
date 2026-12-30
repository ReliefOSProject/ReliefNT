/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Auxiliary station and UMAC scan ABI follow OpenBSD iwm and Linux v6.12
 * iwlwifi under their BSD options. See LICENSE.iwm for attribution.
 */
#include "scan.h"
#include "transport_internal.h"

_Static_assert(sizeof(struct iwm_scan_config) == 36, "UMAC config v1 layout");
_Static_assert(sizeof(struct iwm_scan_req_umac) == 52, "UMAC request v8 layout");
_Static_assert(sizeof(struct iwm_scan_channel_cfg_umac) == 8, "UMAC channel v1/v2 layout");
_Static_assert(sizeof(struct iwm_umac_scan_complete) == 16, "UMAC completion layout");
_Static_assert(sizeof(struct iwm_scan_req_umac) + 64 * sizeof(struct iwm_scan_channel_cfg_umac) +
               sizeof(struct iwm_scan_req_umac_tail_v2) <= IWL9000_COMMAND_MAX, "maximum scan command");

/** @brief Match a checked BSS against the active user filters.
 * @param scan Exclusive active scanner. @param bss Checked copied network.
 * @return True when each non-wildcard filter matches.
 */
static bool scan_matches(const struct iwl9000_scan *scan, const struct iwl9000_bss_info *bss)
{
    const struct iwl9000_scan_target *filter = &scan->target;
    if (filter->frequency && filter->frequency != bss->network.frequency) return false;
    if (filter->channel_mask) {
        unsigned i = 0;
        while (i < IWL9000_NVM_CHANNELS &&
               scan->profile->channels[i].frequency != bss->network.frequency) ++i;
        if (i == IWL9000_NVM_CHANNELS || !(filter->channel_mask & BIT_ULL(i))) return false;
    }
    if (filter->ssid_len && (filter->ssid_len != bss->network.ssid_len ||
        __builtin_memcmp(filter->ssid, bss->network.ssid, filter->ssid_len)))
        return false;
    static const uint8_t wildcard[6];
    return !__builtin_memcmp(filter->bssid, wildcard, sizeof(wildcard)) ||
           !__builtin_memcmp(filter->bssid, bss->network.bssid, sizeof(wildcard));
}

/** @brief Handle bounded scan/MCC events and chain unrelated notifications.
 * @param context Retained scanner. @param event Borrowed checked transport event.
 * @return Zero or a firmware-protocol/previous-consumer errno. Bad air frames
 * are counted drops. This callback never waits, sends a command or allocates.
 */
static int scan_notification(void *context, const struct iwl9000_notification *event)
{
    struct iwl9000_scan *scan = context;
    if (!event->group && event->opcode == IWM_MCC_CHUB_UPDATE_CMD) {
        if (event->size != sizeof(struct iwm_mcc_chub_notif)) return -EBADMSG;
        __builtin_memcpy(&scan->pending_mcc, event->data, sizeof(scan->pending_mcc));
        scan->pending_source = event->data[2];
        ++scan->regulatory_generation;
        scan->regulatory_pending = true;
        scan->profile->ready = scan->configured = false;
        scan->count = 0;
    } else if (!event->group && event->opcode == IWM_SCAN_COMPLETE_UMAC) {
        if (event->size != sizeof(struct iwm_umac_scan_complete)) return -EBADMSG;
        struct iwm_umac_scan_complete completion;
        __builtin_memcpy(&completion, event->data, sizeof(completion));
        if (completion.uid || !scan->active) return -EBADMSG;
        if (completion.status != IWM_SCAN_OFFLOAD_COMPLETED && completion.status != IWM_SCAN_OFFLOAD_ABORTED)
            return -EBADMSG;
        scan->error = completion.status == IWM_SCAN_OFFLOAD_ABORTED ? -ECANCELED : 0;
        if (scan->regulatory_pending) scan->error = -EAGAIN;
        scan->active = scan->aborting = false;
        scan->done = true;
        iwl9000_trace(scan->transport, "scan-complete", scan->error);
        return 0;
    } else if (!event->group && event->opcode == IWM_REPLY_RX_MPDU_CMD && scan->active) {
        int rc = iwl9000_receive_bss(scan->profile, event, &scan->candidate);
        if (rc < 0) ++scan->dropped;
        if (rc != 1 || !scan_matches(scan, &scan->candidate.bss)) return 0;
        unsigned slot;
        for (slot = 0; slot < scan->count; ++slot) {
            const struct iwl9000_scan_target *old = &scan->results[slot].bss.network;
            const struct iwl9000_scan_target *found = &scan->candidate.bss.network;
            if (old->frequency == found->frequency && !__builtin_memcmp(old->bssid, found->bssid, 6))
                break;
        }
        if (slot == IWL9000_SCAN_RESULTS) return 0;
        /* A hidden beacon must not erase a known directed probe response. */
        if (slot < scan->count && !scan->candidate.bss.network.ssid_len &&
            scan->results[slot].bss.network.ssid_len)
            return 0;
        scan->results[slot] = scan->candidate;
        if (slot == scan->count) ++scan->count;
        return 0;
    }
    return scan->previous ? scan->previous(scan->previous_context, event) : 0;
}

/** @copydoc iwl9000_scan_detach */
void iwl9000_scan_detach(struct iwl9000_scan *scan, struct iwl9000_transport *transport)
{
    if (!scan || !transport || transport->notification != scan_notification ||
        transport->notification_context != scan)
        return;
    transport->notification = scan->previous;
    transport->notification_context = scan->previous_context;
    scan->configured = false;
}

/** @brief Select only represented legacy API-46 scan/station layouts.
 * @param scan Scanner with retained validated metadata.
 * @return Zero or EOPNOTSUPP before changing firmware state.
 */
static int scan_versions(struct iwl9000_scan *scan)
{
    const struct iwl9000_firmware *fw = scan->firmware;
    if (!iwl9000_firmware_capability(fw, IWM_UCODE_TLV_CAPA_UMAC_SCAN)) return -EOPNOTSUPP;
    bool adaptive2 = iwl9000_firmware_api(fw, IWM_UCODE_TLV_API_ADAPTIVE_DWELL_V2);
    bool adaptive = iwl9000_firmware_api(fw, IWM_UCODE_TLV_API_ADAPTIVE_DWELL);
    uint8_t fallback = adaptive2 ? 8 : adaptive ? 7 : 1;
    scan->request_version = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_SCAN_REQ_UMAC,
                                                              false, fallback);
    if (scan->request_version != 1 && scan->request_version != 6 &&
        scan->request_version != 7 && scan->request_version != 8)
        return -EOPNOTSUPP;
    if ((scan->request_version == 8 && !adaptive2) || (scan->request_version == 7 && !adaptive))
        return -EOPNOTSUPP;
    uint8_t config_version = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_SCAN_CFG_CMD,
                                                               false, 1);
    if (config_version != 1 && config_version != 2) return -EOPNOTSUPP;
    fallback = iwl9000_firmware_api(fw, IWM_UCODE_TLV_API_STA_TYPE) ? 10 : 7;
    scan->station_version = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_ADD_STA,
                                                              false, fallback);
    if (scan->station_version != 7 && scan->station_version != 10) return -EOPNOTSUPP;
    uint8_t complete = iwl9000_firmware_command_version(fw, 0, IWM_SCAN_COMPLETE_UMAC, true, 1);
    if (complete != 1) return -EOPNOTSUPP;
    if (iwl9000_firmware_command_version(fw, 0, IWM_REPLY_RX_MPDU_CMD, true, 2) != 2)
        return -EOPNOTSUPP;
    scan->extended_tail = iwl9000_firmware_api(fw, IWM_UCODE_TLV_API_SCAN_EXT_CHAN_VER);
    return 0;
}

/** @brief Register the auxiliary station after enabling its empty scheduler queue.
 * @param scan Exclusive runtime scanner with selected versions.
 * @return Zero or queue, station-status or transport errno.
 */
static int scan_auxiliary(struct iwl9000_scan *scan)
{
    uint8_t queue = iwl9000_firmware_capability(scan->firmware, IWM_UCODE_TLV_CAPA_DQA_SUPPORT) ?
                    IWM_DQA_AUX_QUEUE : IWM_AUX_QUEUE;
    int rc = iwl9000_transport_enable_queue(scan->transport, scan->firmware, queue,
                                             IWM_TX_FIFO_MCAST, IWL9000_AUX_STA_ID, IWM_MAX_TID_COUNT);
    if (rc) return rc;
    const struct iwm_add_sta_cmd station = {
        .sta_id = IWL9000_AUX_STA_ID,
        .station_type = scan->station_version == 10 ? IWM_STA_AUX_ACTIVITY : 0,
        .mac_id_n_color = IWM_FW_CMD_ID_AND_COLOR(IWM_MAC_INDEX_AUX, 0),
        .tfd_queue_msk = 1u << queue, .tid_disable_tx = UINT16_MAX,
    };
    uint32_t status = 0, length = 0;
    uint32_t size = scan->station_version == 10 ? sizeof(station) : sizeof(struct iwm_add_sta_cmd_v7);
    iwl9000_trace_station_request(scan->transport, IWM_ADD_STA, IWM_LONG_GROUP,
                                  scan->station_version, queue, &station);
    rc = iwl9000_transport_command(scan->transport, IWM_ADD_STA, IWM_LONG_GROUP,
                                     scan->station_version, &station, size,
                                     &status, sizeof(status), &length);
    if (rc) return rc;
    iwl9000_trace_station_status(scan->transport, status);
    if (length != sizeof(status)) return -EBADMSG;
    return (status & IWM_ADD_STA_STATUS_MASK) == IWM_ADD_STA_SUCCESS ? 0 : -EIO;
}

/** @brief Configure foreground dwell, antenna masks, identity and allowed channels.
 * @param scan Exclusive initialized auxiliary station and current profile.
 * @return Zero or geographic/configuration/transport errno.
 */
static int scan_configure(struct iwl9000_scan *scan)
{
    uint8_t *bytes = scan->command;
    __builtin_memset(bytes, 0, sizeof(scan->command));
    /* Linux selects the CDB scan layout by device family, independently of
     * the command-version TLV. The 9000 family always uses the v1 payload.
     */
    struct iwm_scan_config *config = (struct iwm_scan_config *)bytes;
    uint32_t header = sizeof(*config);
    uint8_t count = 0;
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        if (!scan->profile->channels[i].enabled) continue;
        if (count == scan->firmware->scan_channels) return -E2BIG;
        bytes[header + count++] = (uint8_t)scan->profile->channels[i].number;
    }
    if (!count || !scan->profile->ready) return -EACCES;
    config->flags = IWM_SCAN_CONFIG_FLAG_ACTIVATE | IWM_SCAN_CONFIG_FLAG_ALLOW_CHUB_REQS |
        IWM_SCAN_CONFIG_FLAG_SET_TX_CHAINS | IWM_SCAN_CONFIG_FLAG_SET_RX_CHAINS |
        IWM_SCAN_CONFIG_FLAG_SET_AUX_STA_ID | IWM_SCAN_CONFIG_FLAG_SET_ALL_TIMES |
        IWM_SCAN_CONFIG_FLAG_SET_LEGACY_RATES | IWM_SCAN_CONFIG_FLAG_SET_MAC_ADDR |
        IWM_SCAN_CONFIG_FLAG_SET_CHANNEL_FLAGS | IWM_SCAN_CONFIG_N_CHANNELS((uint32_t)count) |
        IWM_SCAN_CONFIG_FLAG_CLEAR_FRAGMENTED;
    config->tx_chains = scan->nvm->tx_antennas;
    config->rx_chains = scan->nvm->rx_antennas;
    const uint32_t rates = 0xfffu;
    config->legacy_rates = rates | IWM_SCAN_CONFIG_SUPPORTED_RATE(rates);
    config->dwell_active = 10;
    config->dwell_passive = 110;
    config->dwell_fragmented = 44;
    config->dwell_extended = 90;
    __builtin_memcpy(config->mac_addr, scan->nvm->mac, sizeof(config->mac_addr));
    config->bcast_sta_id = IWL9000_AUX_STA_ID;
    config->channel_flags = IWM_CHANNEL_FLAG_EBS | IWM_CHANNEL_FLAG_ACCURATE_EBS |
        IWM_CHANNEL_FLAG_EBS_ADD | IWM_CHANNEL_FLAG_PRE_SCAN_PASSIVE2ACTIVE;
    int rc = iwl9000_transport_command(scan->transport, IWM_SCAN_CFG_CMD, IWM_LONG_GROUP, 0,
                                         bytes, header + scan->firmware->scan_channels, NULL, 0, NULL);
    if (!rc && scan->regulatory_pending) rc = -EAGAIN;
    scan->configured = !rc;
    __builtin_memset(bytes, 0, sizeof(scan->command));
    return rc;
}

/** @copydoc iwl9000_scan_initialize */
int iwl9000_scan_initialize(struct iwl9000_scan *scan, struct iwl9000_transport *transport,
                              const struct iwl9000_firmware *firmware, const struct iwl9000_nvm *nvm,
                              struct iwl9000_regulatory *profile)
{
    if (!scan || !transport || !transport->ops || !firmware || !nvm || !profile ||
        !firmware->scan_channels || firmware->scan_channels > 64 || !nvm->tx_antennas || !nvm->rx_antennas)
        return -EINVAL;
    int rc = iwl9000_transport_error(transport);
    if (rc) return rc;
    if (transport->state != IWL9000_TRANSPORT_ALIVE || !transport->commands_ready ||
        transport->image_type != IWL9000_IMAGE_RUNTIME)
        return -ENETDOWN;
    if (scan->transport) return -EALREADY;
    scan->transport = transport;
    scan->firmware = firmware;
    scan->nvm = nvm;
    scan->profile = profile;
    rc = scan_versions(scan);
    if (rc) return rc;
    scan->previous = transport->notification;
    scan->previous_context = transport->notification_context;
    transport->notification = scan_notification;
    transport->notification_context = scan;
    rc = scan_auxiliary(scan);
    if (!rc) {
        rc = scan->regulatory_pending ? iwl9000_scan_refresh_regulatory(scan) : scan_configure(scan);
        if (rc == -EAGAIN && scan->regulatory_pending) rc = iwl9000_scan_refresh_regulatory(scan);
    }
    scan->error = rc;
    return rc;
}

/** @brief Build a bounded legacy probe template with per-band supported rates.
 * @param scan Scanner providing identity, bands and firmware probe bound.
 * @param probe Zeroed writable extended template, retained in command scratch.
 * @return Zero or EMSGSIZE. No scan command is sent on failure.
 */
static int scan_probe(struct iwl9000_scan *scan, struct iwm_scan_probe_req *probe)
{
    static const uint8_t rates24[] = {1, 8, 2, 4, 11, 22, 12, 18, 24, 36, 50, 4, 48, 72, 96, 108};
    static const uint8_t rates5[] = {1, 8, 12, 18, 24, 36, 48, 72, 96, 108};
    uint8_t *bytes = probe->buf;
    bytes[0] = 0x40;
    __builtin_memset(bytes + 4, 0xff, 6);
    __builtin_memcpy(bytes + 10, scan->nvm->mac, 6);
    __builtin_memset(bytes + 16, 0xff, 6);
    probe->mac_header.len = 26; /* Empty SSID follows the management header. */
    uint16_t used = 26;
    if (scan->nvm->sku & IWM_NVM_SKU_CAP_BAND_24GHZ) {
        probe->band_data[0].offset = used;
        __builtin_memcpy(bytes + used, rates24, sizeof(rates24));
        used += sizeof(rates24);
        if (iwl9000_firmware_capability(scan->firmware, IWM_UCODE_TLV_CAPA_DS_PARAM_SET_IE_SUPPORT)) {
            bytes[used++] = 3;
            bytes[used++] = 1;
            bytes[used++] = 0;
        }
        probe->band_data[0].len = used - probe->band_data[0].offset;
    }
    if (scan->nvm->sku & IWM_NVM_SKU_CAP_BAND_52GHZ) {
        probe->band_data[1].offset = used;
        __builtin_memcpy(bytes + used, rates5, sizeof(rates5));
        used += sizeof(rates5);
        probe->band_data[1].len = sizeof(rates5);
    }
    probe->common_data.offset = used;
    return used <= scan->firmware->probe_limit ? 0 : -EMSGSIZE;
}

/** @brief Fill the represented request prefix and return its variable channel area.
 * @param scan Exclusive scanner with zeroed command scratch.
 * @param target Validated requested SSID/filter, borrowed until return.
 * @param out_channel Receives the version-specific channel parameters.
 * @return Version-specific channel array within scratch.
 */
static uint8_t *scan_request_prefix(struct iwl9000_scan *scan, const struct iwl9000_scan_target *target,
                                      struct iwm_scan_umac_chan_param **out_channel)
{
    struct iwm_scan_req_umac *request = (struct iwm_scan_req_umac *)scan->command;
    request->ooc_priority = IWM_SCAN_PRIORITY_HIGH;
    request->general_flags = IWM_UMAC_SCAN_GEN_FLAGS_PASS_ALL | IWM_UMAC_SCAN_GEN_FLAGS_ITER_COMPLETE;
    if (target->ssid_len) request->general_flags |= IWM_UMAC_SCAN_GEN_FLAGS_PRE_CONNECT;
    else request->general_flags |= IWM_UMAC_SCAN_GEN_FLAGS_PASSIVE;
    uint8_t *data;
    switch (scan->request_version) {
    case 8:
        request->v8.active_dwell[0] = 10;
        request->v8.passive_dwell[0] = 110;
        request->v8.adwell_default_n_aps = 2;
        request->v8.adwell_default_n_aps_social = 10;
        request->v8.general_flags2 = IWM_UMAC_SCAN_GEN_FLAGS2_ALLOW_CHNL_REORDER;
        request->v8.adwell_max_budget = target->ssid_len ? 100 : 300;
        request->v8.scan_priority = IWM_SCAN_PRIORITY_HIGH;
        request->general_flags |= IWM_UMAC_SCAN_GEN_FLAGS_ADAPTIVE_DWELL;
        *out_channel = &request->v8.channel;
        data = request->v8.data;
        break;
    case 7:
        request->v7.active_dwell = 10;
        request->v7.passive_dwell = 110;
        request->v7.fragmented_dwell = 44;
        request->v7.adwell_default_n_aps = 2;
        request->v7.adwell_default_n_aps_social = 10;
        request->v7.adwell_max_budget = target->ssid_len ? 100 : 300;
        request->v7.scan_priority = IWM_SCAN_PRIORITY_HIGH;
        request->general_flags |= IWM_UMAC_SCAN_GEN_FLAGS_ADAPTIVE_DWELL;
        *out_channel = &request->v7.channel;
        data = request->v7.data;
        break;
    case 6:
        request->v6.active_dwell = 10;
        request->v6.passive_dwell = 110;
        request->v6.fragmented_dwell = 44;
        request->v6.extended_dwell = 90;
        request->v6.scan_priority = IWM_SCAN_PRIORITY_HIGH;
        request->general_flags |= IWM_UMAC_SCAN_GEN_FLAGS_EXTENDED_DWELL;
        *out_channel = &request->v6.channel;
        data = request->v6.data;
        break;
    default:
        request->v1.active_dwell = 10;
        request->v1.passive_dwell = 110;
        request->v1.fragmented_dwell = 44;
        request->v1.extended_dwell = 90;
        request->v1.scan_priority = IWM_SCAN_PRIORITY_HIGH;
        request->general_flags |= IWM_UMAC_SCAN_GEN_FLAGS_EXTENDED_DWELL;
        *out_channel = &request->v1.channel;
        data = request->v1.data;
        break;
    }
    return data;
}

/** @copydoc iwl9000_scan_start */
int iwl9000_scan_start(struct iwl9000_scan *scan, const struct iwl9000_scan_target *target, uint64_t token)
{
    if (!scan || !scan->transport || !target || !token ||
        target->ssid_len > IEEE80211_MAX_SSID_LEN || (target->bssid[0] & 1u))
        return -EINVAL;
    int rc = iwl9000_transport_error(scan->transport);
    if (rc) return rc;
    if (scan->active) return -EBUSY;
    /* Retire pre-existing RX before UID zero and a new software token become
     * active. MCC withdrawal in this drain must precede the admission check.
     */
    (void)iwl9000_transport_interrupt(scan->transport);
    rc = iwl9000_transport_receive(scan->transport, IWL9000_RX_COUNT);
    if (rc < 0) return rc;
    if (!scan->configured || !scan->profile->ready || scan->regulatory_pending) return -EACCES;
    __builtin_memset(scan->command, 0, sizeof(scan->command));
    struct iwm_scan_umac_chan_param *parameters;
    uint8_t *data = scan_request_prefix(scan, target, &parameters);
    struct iwm_scan_channel_cfg_umac *channels = (struct iwm_scan_channel_cfg_umac *)data;
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        const struct iwl9000_nvm_channel *channel = &scan->profile->channels[i];
        if (!channel->enabled || (target->frequency && channel->frequency != target->frequency) ||
            (target->channel_mask && !(target->channel_mask & BIT_ULL(i)))) continue;
        if (parameters->count == scan->firmware->scan_channels) return -E2BIG;
        struct iwm_scan_channel_cfg_umac *entry = &channels[parameters->count++];
        entry->channel_num = (uint8_t)channel->number;
        if (scan->extended_tail) {
            entry->v2.band = channel->number <= 14 ? IWM_PHY_BAND_24 : IWM_PHY_BAND_5;
            entry->v2.iter_count = 1;
        } else {
            entry->v1.iter_count = 1;
        }
        if (target->ssid_len && (channel->flags & IWM_NVM_CHANNEL_ACTIVE) &&
            !(channel->flags & (IWM_NVM_CHANNEL_RADAR | IWM_NVM_CHANNEL_DFS)))
            entry->flags = 1;
    }
    if (!parameters->count) return -EINVAL;
    uint8_t *tail_bytes = data + scan->firmware->scan_channels * sizeof(*channels);
    struct iwm_scan_req_umac_tail_v2 *tail = (struct iwm_scan_req_umac_tail_v2 *)tail_bytes;
    tail->schedule[0].iter_count = 1;
    struct iwm_ssid_ie *direct;
    uint32_t tail_size;
    if (scan->extended_tail) {
        rc = scan_probe(scan, &tail->preq);
        direct = tail->direct_scan;
        tail_size = sizeof(*tail);
    } else {
        /* Build v2 in retained scratch, then compact its segment table to v1. */
        rc = scan_probe(scan, &tail->preq);
        struct iwm_scan_req_umac_tail_v1 *legacy = (struct iwm_scan_req_umac_tail_v1 *)tail_bytes;
        __builtin_memmove(&legacy->preq.common_data, &tail->preq.common_data,
                            sizeof(tail->preq.common_data) + sizeof(tail->preq.buf));
        direct = legacy->direct_scan;
        tail_size = sizeof(*legacy);
    }
    if (rc) return rc;
    direct[0].len = target->ssid_len;
    __builtin_memcpy(direct[0].ssid, target->ssid, target->ssid_len);
    uint32_t size = (uint32_t)(tail_bytes - scan->command) + tail_size;
    if (size > sizeof(scan->command)) return -EMSGSIZE;
    scan->target = *target;
    scan->token = token;
    scan->count = scan->dropped = 0;
    __builtin_memset(scan->results, 0, sizeof(scan->results));
    scan->done = scan->aborting = false;
    scan->error = 0;
    scan->active = true;
    scan->deadline_us = scan->transport->ops->now_us(scan->transport->context) + UINT64_C(15000000);
    iwl9000_trace(scan->transport, "scan-start", -EINPROGRESS);
    rc = iwl9000_transport_command(scan->transport, IWM_SCAN_REQ_UMAC, IWM_LONG_GROUP, 0,
                                     scan->command, size, NULL, 0, NULL);
    __builtin_memset(scan->command, 0, sizeof(scan->command));
    if (rc) {
        if (scan->done) rc = iwl9000_transport_fail(scan->transport, -EBADMSG);
        scan->active = scan->done = false;
        scan->count = 0;
        scan->error = rc;
    }
    iwl9000_trace(scan->transport, "scan-start", rc);
    return rc;
}

/** @copydoc iwl9000_scan_abort */
int iwl9000_scan_abort(struct iwl9000_scan *scan)
{
    if (!scan || !scan->transport) return -EINVAL;
    if (!scan->active || scan->aborting) return 0;
    int rc = iwl9000_transport_error(scan->transport);
    if (rc) return rc;
    const struct iwm_umac_scan_abort command = {0};
    scan->aborting = true;
    rc = iwl9000_transport_command(scan->transport, IWM_SCAN_ABORT_UMAC, IWM_LONG_GROUP, 0,
                                     &command, sizeof(command), NULL, 0, NULL);
    if (rc) scan->aborting = false;
    else if (scan->active)
        scan->deadline_us = scan->transport->ops->now_us(scan->transport->context) + UINT64_C(2000000);
    return rc;
}

/** @copydoc iwl9000_scan_check_timeout */
int iwl9000_scan_check_timeout(struct iwl9000_scan *scan)
{
    if (!scan || !scan->transport) return -EINVAL;
    if (!scan->active || scan->transport->ops->now_us(scan->transport->context) < scan->deadline_us) return 0;
    scan->active = scan->aborting = false;
    scan->done = true;
    scan->error = iwl9000_transport_fail(scan->transport, -ETIMEDOUT);
    iwl9000_trace(scan->transport, "scan-timeout", scan->error);
    return scan->error;
}

/** @copydoc iwl9000_scan_refresh_regulatory */
int iwl9000_scan_refresh_regulatory(struct iwl9000_scan *scan)
{
    if (!scan || !scan->transport) return -EINVAL;
    int rc = iwl9000_transport_error(scan->transport);
    if (rc) return rc;
    if (!scan->regulatory_pending) return 0;
    if (scan->active) {
        rc = iwl9000_scan_abort(scan);
        return rc ? rc : -EINPROGRESS;
    }
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        uint32_t generation = scan->regulatory_generation;
        rc = iwl9000_regulatory_update(scan->transport, scan->firmware, scan->nvm,
                                         scan->pending_mcc, scan->pending_source, scan->profile);
        if (rc) break;
        if (generation != scan->regulatory_generation) {
            scan->profile->ready = false;
            rc = -EAGAIN;
            continue;
        }
        scan->regulatory_pending = false;
        rc = scan_configure(scan);
        if (!rc) return 0;
        if (!scan->regulatory_pending) break;
    }
    scan->regulatory_pending = true;
    scan->profile->ready = scan->configured = false;
    return rc;
}
