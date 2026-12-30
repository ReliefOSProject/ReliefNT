/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Context sequencing and firmware layouts follow OpenBSD iwm and Linux v6.12
 * iwlwifi under their BSD options. See LICENSE.iwm for the complete notices.
 */
#include "context.h"
#include "transport_internal.h"

#define IWL9000_RATE_MASK ((1u << IWL9000_LEGACY_RATES) - 1u)

_Static_assert(sizeof(struct iwm_phy_context_cmd) == 36, "legacy PHY context layout");
_Static_assert(sizeof(struct iwm_phy_context_cmd_uhb) == 40, "extended PHY context layout");
_Static_assert(sizeof(struct iwm_mac_ctx_cmd) == 148, "legacy MAC context layout");
_Static_assert(sizeof(struct iwm_binding_cmd_v1) == 24, "binding v1 layout");
_Static_assert(sizeof(struct iwm_time_event_cmd) == 36, "time event v2 layout");
_Static_assert(sizeof(struct iwm_lq_cmd) == 88, "legacy link quality layout");

/** @brief Return this association's MAC/PHY/binding identity and generation.
 * @param context Exclusive context. @return Firmware id zero and current color.
 */
static uint32_t context_identity(const struct iwl9000_context *context)
{
    return IWM_FW_CMD_ID_AND_COLOR(0, context->color);
}

/** @brief Track protected-session scheduling without reentering commands.
 * @param argument Retained context. @param event Borrowed transport event.
 * @return Zero or a malformed-notification/previous-consumer errno.
 * Captures notifications that precede the ADD acknowledgement. Old colors and
 * retired UIDs cannot change the current association's protection state.
 */
static int context_notification(void *argument, const struct iwl9000_notification *event)
{
    struct iwl9000_context *context = argument;
    if (event->group || event->opcode != IWM_TIME_EVENT_NOTIFICATION)
        return context->previous ? context->previous(context->previous_context, event) : 0;
    if (event->size != sizeof(struct iwm_time_event_notif)) return -EBADMSG;
    struct iwm_time_event_notif notification;
    __builtin_memcpy(&notification, event->data, sizeof(notification));
    if (notification.id_and_color != context_identity(context)) return 0;
    const uint32_t actions = IWM_TE_V2_NOTIF_HOST_EVENT_START | IWM_TE_V2_NOTIF_HOST_EVENT_END;
    if (!notification.action || (notification.action & ~actions) || notification.status > 1)
        return -EBADMSG;
    if (context->time_event_adding) {
        if (context->early_event && context->early_id != notification.unique_id) return -EBADMSG;
        context->early_event = true;
        context->early_id = notification.unique_id;
        context->early_actions |= notification.action;
    } else if (context->time_event_active && notification.unique_id == context->time_event_id) {
        if (notification.action & IWM_TE_V2_NOTIF_HOST_EVENT_START)
            context->time_event_started = notification.status != 0;
        if (notification.action & IWM_TE_V2_NOTIF_HOST_EVENT_END) {
            context->time_event_active = false;
            context->time_event_ended = true;
        }
    } else {
        return 0;
    }
    context->time_event_notification = notification;
    context->time_event_notification_received = true;
    if (!notification.status) {
        context->time_event_error = -EBUSY;
        context->time_event_active = false;
        context->time_event_started = false;
    }
    iwl9000_trace(context->transport, "time-event-notification", context->time_event_error);
    return 0;
}

/** @brief Select the represented legacy layouts before any firmware mutation.
 * @param context Initialized metadata pointers. @return Zero or EOPNOTSUPP.
 */
static int context_versions(struct iwl9000_context *context)
{
    const struct iwl9000_firmware *fw = context->firmware;
    context->phy_version = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_PHY_CONTEXT_CMD, false, 1);
    context->channel_version = iwl9000_firmware_capability(fw, IWM_UCODE_TLV_CAPA_ULTRA_HB_CHANNELS) ? 2 : 1;
    context->mac_version = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_MAC_CONTEXT_CMD, false, 4);
    context->station_version = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_ADD_STA, false,
        iwl9000_firmware_api(fw, IWM_UCODE_TLV_API_STA_TYPE) ? 10 : 7);
    context->binding_version = iwl9000_firmware_capability(fw, IWM_UCODE_TLV_CAPA_BINDING_CDB_SUPPORT) ? 2 : 1;
    context->quota_version = iwl9000_firmware_api(fw, IWM_UCODE_TLV_API_QUOTA_LOW_LATENCY) ? 2 : 1;
    uint8_t binding = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_BINDING_CONTEXT_CMD,
                                                       false, context->binding_version);
    uint8_t quota = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_TIME_QUOTA_CMD,
                                                     false, context->quota_version);
    uint8_t quality = iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_LQ_CMD, false, 2);
    if ((context->phy_version != 1 && context->phy_version != 2) ||
        (context->mac_version != 1 && context->mac_version != 4) ||
        (context->station_version != 7 && context->station_version != 10) ||
        binding != context->binding_version || quota != context->quota_version ||
        (quality != 2 && quality != 3) ||
        iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_TIME_EVENT_CMD, false, 2) != 2 ||
        iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_TIME_EVENT_CMD, true, 1) != 1 ||
        iwl9000_firmware_command_version(fw, 0, IWM_TIME_EVENT_NOTIFICATION, true, 1) != 1 ||
        iwl9000_firmware_command_version(fw, IWM_LONG_GROUP, IWM_TXPATH_FLUSH, false, 1) != 1)
        return -EOPNOTSUPP;
    return 0;
}

/** @copydoc iwl9000_context_initialize */
int iwl9000_context_initialize(struct iwl9000_context *context,
                                struct iwl9000_transport *transport,
                                const struct iwl9000_firmware *firmware,
                                const struct iwl9000_nvm *nvm,
                                const struct iwl9000_regulatory *profile)
{
    if (!context || !transport || !transport->ops || !firmware || !nvm || !profile ||
        !nvm->tx_antennas || (nvm->tx_antennas & ~7u) ||
        !nvm->rx_antennas || (nvm->rx_antennas & ~7u))
        return -EINVAL;
    if (context->ready) return -EALREADY;
    context->transport = transport;
    context->firmware = firmware;
    context->nvm = nvm;
    context->profile = profile;
    int rc = context_versions(context);
    iwl9000_trace(transport, "station-context-versions", rc);
    if (rc) return rc;
    context->queue = iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_DQA_SUPPORT) ?
                     IWM_DQA_MIN_MGMT_QUEUE : 0;
    rc = iwl9000_transport_enable_queue(transport, firmware, context->queue,
                                         IWM_TX_FIFO_BE, IWL9000_AP_STA_ID, IWM_MAX_TID_COUNT);
    iwl9000_trace(transport, "station-context-queue", rc);
    if (rc) return rc;
    context->previous = transport->notification;
    context->previous_context = transport->notification_context;
    transport->notification = context_notification;
    transport->notification_context = context;
    context->ready = true;
    return 0;
}

/** @brief Check the current geographic profile for the selected AP channel.
 * @param context Exclusive context. @param frequency AP frequency in MHz.
 * @return Borrowed permitted channel or NULL after revocation.
 */
static const struct iwl9000_nvm_channel *context_channel(const struct iwl9000_context *context,
                                                         uint32_t frequency)
{
    if (!context->profile->ready) return NULL;
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        const struct iwl9000_nvm_channel *channel = &context->profile->channels[i];
        if (channel->enabled && channel->frequency == frequency) return channel;
    }
    return NULL;
}

/** @brief Send a fixed legacy command with its checked generic acknowledgement.
 * @param context Exclusive context. @param opcode Legacy command ID.
 * @param data Borrowed payload. @param size Exact layout bytes.
 * @return Zero or command errno. No caller-owned payload survives return.
 */
static int context_command(struct iwl9000_context *context, uint8_t opcode,
                            const void *data, uint32_t size)
{
    return iwl9000_transport_command(context->transport, opcode, 0, 0,
                                      data, size, NULL, 0, NULL);
}

/** @brief Add/remove the sole 20 MHz legacy PHY without enabling aggregation.
 * @param context Exclusive context with selected AP. @param action ADD or REMOVE.
 * @return Zero or a geographic/command errno.
 */
static int context_phy(struct iwl9000_context *context, uint32_t action)
{
    const struct iwl9000_nvm_channel *channel = context_channel(context, context->peer.bss.network.frequency);
    if (!channel && action != IWM_FW_CTXT_ACTION_REMOVE) return -EACCES;
    struct iwm_phy_context_cmd_uhb command = {
        .id_and_color = context_identity(context), .action = action,
        .txchain_info = context->nvm->tx_antennas,
        .rxchain_info = (uint32_t)context->nvm->rx_antennas << IWM_PHY_RX_CHAIN_VALID_POS |
                        1u << IWM_PHY_RX_CHAIN_CNT_POS | 1u << IWM_PHY_RX_CHAIN_MIMO_CNT_POS,
    };
    if (channel) {
        command.ci.band = channel->number <= 14 ? IWM_PHY_BAND_24 : IWM_PHY_BAND_5;
        command.ci.channel = channel->number;
    }
    /* Linux iwl_mvm_phy_ctxt_apply() selects channel-info width from this
     * capability even for PHY command versions 1 and 2. API-46 AC 9462 firmware
     * sets it for its 2.4/5 GHz channels too. All fields after ci move by four
     * bytes along with the channel field, including both antenna masks.
     */
    if (context->channel_version == 2)
        return context_command(context, IWM_PHY_CONTEXT_CMD, &command, sizeof(command));
    const struct iwm_phy_context_cmd legacy = {
        .id_and_color = command.id_and_color, .action = command.action,
        .ci = {.band = command.ci.band, .channel = (uint8_t)command.ci.channel},
        .txchain_info = command.txchain_info, .rxchain_info = command.rxchain_info,
    };
    return context_command(context, IWM_PHY_CONTEXT_CMD, &legacy, sizeof(legacy));
}

/** @brief Build the ACK-rate masks including mandatory modulation fallbacks.
 * @param peer Checked negotiated legacy rates. @param cck Writable CCK mask.
 * @param ofdm Writable OFDM mask.
 */
static void context_ack_rates(const struct iwl9000_peer *peer, uint32_t *cck, uint32_t *ofdm)
{
    *cck = peer->basic_rates & 15u;
    *ofdm = peer->basic_rates >> 4;
    if (peer->bss.network.frequency < 2500) {
        unsigned lowest = 0;
        while (lowest < 4 && !(*cck & (1u << lowest))) ++lowest;
        *cck |= (1u << lowest) - 1u;
        *cck |= 1;
    } else {
        *cck = 0;
    }
    unsigned lowest = 0;
    while (lowest < 8 && !(*ofdm & (1u << lowest))) ++lowest;
    if (lowest > 4) *ofdm |= 1u << 4;
    if (lowest > 2) *ofdm |= 1u << 2;
    *ofdm |= 1;
}

/** @brief Add/modify/remove the station MAC and its checked beacon timing.
 * @param context Exclusive context. @param action Firmware context action.
 * @param associated Whether AID/DTIM timing can be applied.
 * @return Zero or command errno. Reserved v4 policy fields remain zero.
 */
static int context_mac(struct iwl9000_context *context, uint32_t action, bool associated)
{
    const struct iwl9000_peer *peer = &context->peer;
    struct iwm_mac_ctx_cmd command = {
        .id_and_color = context_identity(context), .action = action,
        .mac_type = IWM_FW_MAC_TYPE_BSS_STA, .tsf_id = IWM_TSF_ID_A,
        .filter_flags = IWM_MAC_FILTER_ACCEPT_GRP | IWM_MAC_FILTER_IN_BEACON,
        .cck_short_preamble = peer->short_preamble ? IWM_MAC_FLG_SHORT_PREAMBLE : 0,
        .short_slot = peer->short_slot ? IWM_MAC_FLG_SHORT_SLOT : 0,
        .protection_flags = peer->protection ? IWM_MAC_PROT_FLG_TGG_PROTECT : 0,
    };
    __builtin_memcpy(command.node_addr, context->nvm->mac, 6);
    __builtin_memcpy(command.bssid_addr, peer->bss.network.bssid, 6);
    uint32_t cck, ofdm;
    context_ack_rates(peer, &cck, &ofdm);
    command.cck_rates = cck;
    command.ofdm_rates = ofdm;
    for (unsigned i = 0; i < IWM_AC_NUM; ++i) {
        command.ac[i].cw_min = peer->bss.network.frequency < 2500 ? 31 : 15;
        command.ac[i].cw_max = 1023;
        command.ac[i].aifsn = 2;
        command.ac[i].fifos_mask = 1u << i;
    }
    command.sta.bi = peer->bss.beacon_interval;
    command.sta.dtim_interval = peer->bss.beacon_interval * peer->dtim_period;
    command.sta.listen_interval = 10;
    if (context->mac_version == 1) {
        command.sta.bi_reciprocal = iwm_reciprocal(command.sta.bi);
        command.sta.dtim_reciprocal = iwm_reciprocal(command.sta.dtim_interval);
    }
    if (associated) {
        uint64_t offset = (uint64_t)peer->dtim_count * peer->bss.beacon_interval * 1024u;
        command.sta.is_assoc = 1;
        command.sta.assoc_id = peer->aid;
        command.sta.dtim_time = peer->system_time + (uint32_t)offset;
        command.sta.dtim_tsf = peer->tsf + offset;
        command.sta.assoc_beacon_arrive_time = peer->system_time;
    }
    return context_command(context, IWM_MAC_CONTEXT_CMD, &command, sizeof(command));
}

/** @brief Bind/unbind MAC zero to PHY zero with matching generation.
 * @param context Exclusive context. @param action ADD or REMOVE.
 * @return Zero or a checked binding-status/command errno.
 */
static int context_binding(struct iwl9000_context *context, uint32_t action)
{
    struct iwm_binding_cmd command = {
        .id_and_color = context_identity(context), .action = action,
        .macs = {context_identity(context), IWM_FW_CTXT_INVALID, IWM_FW_CTXT_INVALID},
        .phy = context_identity(context),
    };
    if (context->peer.bss.network.frequency > 2500 &&
        iwl9000_firmware_capability(context->firmware, IWM_UCODE_TLV_CAPA_CDB_SUPPORT))
        command.lmac_id = IWM_LMAC_5G_INDEX;
    uint32_t status = UINT32_MAX, size = 0;
    int rc = iwl9000_transport_command(context->transport, IWM_BINDING_CONTEXT_CMD, 0, 0,
        &command, context->binding_version == 2 ? sizeof(command) : sizeof(struct iwm_binding_cmd_v1),
        &status, sizeof(status), &size);
    if (rc) return rc;
    if (size != sizeof(status)) return -EBADMSG;
    return status ? -EIO : 0;
}

/** @brief Add/update the AP station or switch its drain-flow flag.
 * @param context Exclusive context. @param modify Modify an existing station.
 * @param drain Restrict the update to enabling station TX draining.
 * @return Zero or a checked station-status/command errno.
 */
static int context_station(struct iwl9000_context *context, bool modify, bool drain)
{
    struct iwm_add_sta_cmd command = {
        .sta_id = IWL9000_AP_STA_ID, .add_modify = modify,
        .mac_id_n_color = context_identity(context), .tid_disable_tx = UINT16_MAX,
        .tfd_queue_msk = 1u << context->queue,
        .assoc_id = context->peer.aid,
        .station_flags_msk = IWM_STA_FLG_FAT_EN_MSK | IWM_STA_FLG_MIMO_EN_MSK,
    };
    if (!modify) __builtin_memcpy(command.addr, context->peer.bss.network.bssid, 6);
    else command.modify_mask = IWM_STA_MODIFY_QUEUES | IWM_STA_MODIFY_TID_DISABLE_TX;
    if (drain) {
        command.modify_mask = 0;
        command.station_flags = command.station_flags_msk = IWM_STA_FLG_DRAIN_FLOW;
    }
    uint32_t status = 0, length = 0;
    uint32_t size = context->station_version == 10 ? sizeof(command) : sizeof(struct iwm_add_sta_cmd_v7);
    iwl9000_trace_station_request(context->transport, IWM_ADD_STA, IWM_LONG_GROUP,
                                  context->station_version, context->queue, &command);
    int rc = iwl9000_transport_command(context->transport, IWM_ADD_STA, IWM_LONG_GROUP,
                                         context->station_version, &command, size,
                                         &status, sizeof(status), &length);
    if (rc) return rc;
    iwl9000_trace_station_status(context->transport, status);
    if (length != sizeof(status)) return -EBADMSG;
    return (status & IWM_ADD_STA_STATUS_MASK) == IWM_ADD_STA_SUCCESS ? 0 : -EIO;
}

/** @brief Configure bounded legacy retries and the management/group basic rate.
 * @param context Exclusive context with an admitted AP station.
 * @param associated Use the final negotiated rate set for unicast data.
 * @return Zero after firmware acknowledgement or command errno. Before
 * association every retry uses the lowest basic rate. Associated data retries
 * descend through supported numeric rates and repeat the slowest fallback.
 * Publishes the basic-rate override only after acknowledgement.
 */
static int context_rates(struct iwl9000_context *context, bool associated)
{
    static const uint8_t plcp[IWL9000_LEGACY_RATES] = {10, 20, 55, 110, 13, 15, 5, 7, 9, 11, 1, 3};
    /* Firmware indices put 11 Mbps CCK before 6 and 9 Mbps OFDM. */
    static const uint8_t descending[IWL9000_LEGACY_RATES] = {11, 10, 9, 8, 7, 6, 3, 5, 4, 2, 1, 0};
    uint16_t basic_rates = context->peer.basic_rates;
    if (!basic_rates) basic_rates = context->peer.rates;
    unsigned basic_index = 0;
    for (unsigned i = 0; i < IWL9000_LEGACY_RATES; ++i)
        if (basic_rates & (1u << descending[i])) basic_index = descending[i];
    uint8_t antenna = context->nvm->tx_antennas & IWM_ANT_B ? IWM_ANT_B :
                      context->nvm->tx_antennas & IWM_ANT_A ? IWM_ANT_A : IWM_ANT_C;
    struct iwm_lq_cmd command = {
        .sta_id = IWL9000_AP_STA_ID,
        .single_stream_ant_msk = antenna, .dual_stream_ant_msk = context->nvm->tx_antennas,
        .agg_time_limit = 4000, .agg_disable_start_th = 3, .agg_frame_cnt_limit = 1,
        .flags = context->peer.protection ? IWM_LQ_FLAG_USE_RTS_MSK : 0,
    };
    uint32_t basic_rate = plcp[basic_index] | (uint32_t)antenna << IWM_RATE_MCS_ANT_POS;
    if (basic_index < 4) basic_rate |= IWM_RATE_MCS_CCK_MSK;
    uint16_t rates = associated ? context->peer.rates : (1u << basic_index);
    unsigned count = 0;
    uint32_t rate = basic_rate;
    for (unsigned i = 0; i < IWL9000_LEGACY_RATES; ++i) {
        unsigned index = descending[i];
        if (!(rates & (1u << index))) continue;
        rate = plcp[index] | (uint32_t)antenna << IWM_RATE_MCS_ANT_POS;
        if (index < 4) rate |= IWM_RATE_MCS_CCK_MSK;
        command.rs_table[count++] = rate;
    }
    while (count < IWM_LQ_MAX_RETRY_NUM) command.rs_table[count++] = rate;
    int rc = context_command(context, IWM_LQ_CMD, &command, sizeof(command));
    if (!rc) context->transport->tx_basic_rate = basic_rate;
    return rc;
}

/** @brief Add/remove association channel protection and retain its complete UID response.
 * @param context Exclusive context. @param add Add a bounded 5000-TU event.
 * @return Zero or protocol/command errno. Scheduling failure is retained in
 * time_event_error for ordinary join teardown by the station worker.
 */
static int context_protect(struct iwl9000_context *context, bool add)
{
    if (!add && !context->time_event_active) return 0;
    struct iwm_time_event_cmd command = {
        .id_and_color = context_identity(context),
        .action = add ? IWM_FW_CTXT_ACTION_ADD : IWM_FW_CTXT_ACTION_REMOVE,
        .id = add ? IWM_TE_BSS_STA_AGGRESSIVE_ASSOC : context->time_event_id,
    };
    if (add) {
        command.interval = command.repeat = 1;
        command.duration = 5000;
        command.max_delay = context->peer.bss.beacon_interval / 2;
        command.policy = IWM_TE_V2_NOTIF_HOST_EVENT_START | IWM_TE_V2_NOTIF_HOST_EVENT_END |
                         IWM_T2_V2_START_IMMEDIATELY;
        context->early_event = false;
        context->early_actions = 0;
        context->time_event_started = context->time_event_ended = false;
        context->time_event_error = 0;
        context->time_event_notification_received = false;
    }
    context->time_event_action = command.action;
    context->time_event_response_received = false;
    context->time_event_adding = add;
    struct iwm_time_event_resp response;
    uint32_t size = 0;
    int rc = iwl9000_transport_command(context->transport, IWM_TIME_EVENT_CMD, 0, 0,
        &command, sizeof(command), &response, sizeof(response), &size);
    context->time_event_adding = false;
    if (rc) return rc;
    if (size != sizeof(response) || response.id_and_color != context_identity(context) ||
        (add && response.id != IWM_TE_BSS_STA_AGGRESSIVE_ASSOC) ||
        (!add && response.unique_id != context->time_event_id))
        return -EBADMSG;
    /* Like Linux iwl_mvm_time_event_response(), use this response to retain
     * the UID. Firmware generations differ in the response status encoding.
     * Only the matching START notification permits authentication traffic.
     */
    context->time_event_response = response;
    context->time_event_response_received = true;
    iwl9000_trace(context->transport, "time-event-response", 0);
    if (!add) {
        context->time_event_active = false;
        return 0;
    }
    context->time_event_id = response.unique_id;
    context->time_event_active = true;
    if (context->early_event) {
        if (context->early_id != response.unique_id) return -EBADMSG;
        context->time_event_started = !context->time_event_error &&
            (context->early_actions & IWM_TE_V2_NOTIF_HOST_EVENT_START) != 0;
        if (context->early_actions & IWM_TE_V2_NOTIF_HOST_EVENT_END) {
            context->time_event_active = false;
            context->time_event_ended = true;
        }
    }
    if (context->time_event_error) context->time_event_active = false;
    return 0;
}

/** @brief Allocate the sole binding's runtime scheduling share.
 * @param context Exclusive context. @param running Admit the binding's quota.
 * @return Zero for firmware-managed dynamic quota, otherwise command errno.
 */
static int context_quota(struct iwl9000_context *context, bool running)
{
    if (iwl9000_firmware_capability(context->firmware, IWM_UCODE_TLV_CAPA_DYNAMIC_QUOTA)) return 0;
    struct iwm_time_quota_cmd command = {0};
    struct iwm_time_quota_cmd_v1 legacy = {0};
    for (unsigned i = 0; i < IWM_MAX_BINDINGS; ++i) {
        command.quotas[i].id_and_color = IWM_FW_CTXT_INVALID;
        legacy.quotas[i].id_and_color = IWM_FW_CTXT_INVALID;
    }
    command.quotas[0].id_and_color = legacy.quotas[0].id_and_color = context_identity(context);
    command.quotas[0].quota = legacy.quotas[0].quota = running ? IWM_MAX_QUOTA : 0;
    return context->quota_version == 2 ?
        context_command(context, IWM_TIME_QUOTA_CMD, &command, sizeof(command)) :
        context_command(context, IWM_TIME_QUOTA_CMD, &legacy, sizeof(legacy));
}

/** @brief Check the peer fields used by firmware before publishing any mutation.
 * @param peer Borrowed prospective peer. @return True for bounded parameters.
 */
static bool context_valid_peer(const struct iwl9000_peer *peer)
{
    static const uint8_t empty[6];
    return peer && peer->bss.network.ssid_len <= IEEE80211_MAX_SSID_LEN &&
           !(peer->bss.network.bssid[0] & 1u) &&
           __builtin_memcmp(peer->bss.network.bssid, empty, 6) && peer->bss.beacon_interval &&
           peer->rates && !(peer->rates & ~IWL9000_RATE_MASK) &&
           !(peer->basic_rates & ~peer->rates) &&
           (peer->bss.network.frequency < 2500 || !(peer->rates & 15u)) &&
           peer->aid <= 2007 && (!peer->dtim_period || peer->dtim_count < peer->dtim_period);
}

/** @copydoc iwl9000_context_open */
int iwl9000_context_open(struct iwl9000_context *context, const struct iwl9000_peer *peer)
{
    if (!context || !context->ready || !context_valid_peer(peer) || peer->aid) return -EINVAL;
    if (context->phy_active || context->mac_active || context->bound || context->station_active)
        return -EBUSY;
    if (!context_channel(context, peer->bss.network.frequency)) return -EACCES;
    int rc = iwl9000_transport_error(context->transport);
    if (rc) return rc;
    context->peer = *peer;
    ++context->color;
    rc = context_phy(context, IWM_FW_CTXT_ACTION_ADD);
    if (!rc) context->phy_active = true;
    if (!rc) rc = context_mac(context, IWM_FW_CTXT_ACTION_ADD, false);
    if (!rc) context->mac_active = true;
    if (!rc) rc = context_binding(context, IWM_FW_CTXT_ACTION_ADD);
    if (!rc) context->bound = true;
    if (!rc) rc = context_station(context, false, false);
    if (!rc) context->station_active = true;
    if (!rc) rc = context_rates(context, false);
    if (!rc) rc = context_protect(context, true);
    return rc ? iwl9000_transport_fail(context->transport, rc) : 0;
}

/** @copydoc iwl9000_context_associate */
int iwl9000_context_associate(struct iwl9000_context *context, const struct iwl9000_peer *peer)
{
    if (!context || !context->ready || !context_valid_peer(peer) || !peer->aid || !peer->dtim_period)
        return -EINVAL;
    if (!context->station_active || !context->bound || !context->mac_active) return -ENOTCONN;
    if (context->associated) return -EALREADY;
    if (context->peer.bss.network.frequency != peer->bss.network.frequency ||
        __builtin_memcmp(context->peer.bss.network.bssid, peer->bss.network.bssid, 6))
        return -EINVAL;
    if (!context_channel(context, peer->bss.network.frequency)) return -EACCES;
    context->peer = *peer;
    int rc = context_station(context, true, false);
    if (!rc) rc = context_mac(context, IWM_FW_CTXT_ACTION_MODIFY, true);
    if (!rc) rc = context_rates(context, true);
    struct iwm_mcast_filter_cmd filter = {.pass_all = 1};
    __builtin_memcpy(filter.bssid, peer->bss.network.bssid, 6);
    if (!rc) rc = context_command(context, IWM_MCAST_FILTER_CMD, &filter, sizeof(filter));
    const struct iwm_device_power_cmd power = {
        .flags = IWM_DEVICE_POWER_FLAGS_POWER_SAVE_ENA_MSK | IWM_DEVICE_POWER_FLAGS_CAM_MSK,
    };
    if (!rc) rc = context_command(context, IWM_POWER_TABLE_CMD, &power, sizeof(power));
    uint64_t keepalive = ((uint64_t)peer->bss.beacon_interval * peer->dtim_period * 3u * 1024u + 999999u) / 1000000u;
    if (keepalive < 25) keepalive = 25;
    const struct iwm_mac_power_cmd mac_power = {
        .id_and_color = context_identity(context), .keep_alive_seconds = (uint16_t)keepalive,
    };
    if (!rc) rc = context_command(context, IWM_MAC_PM_POWER_TABLE, &mac_power, sizeof(mac_power));
    if (!rc) rc = context_quota(context, true);
    if (!rc) rc = context_protect(context, false);
    if (rc) return iwl9000_transport_fail(context->transport, rc);
    context->associated = true;
    return 0;
}

/** @copydoc iwl9000_context_close */
int iwl9000_context_close(struct iwl9000_context *context)
{
    if (!context || !context->ready) return -EINVAL;
    int rc = iwl9000_transport_error(context->transport);
    if (rc) return rc;
    rc = context_protect(context, false);
    if (!rc && context->associated) rc = context_mac(context, IWM_FW_CTXT_ACTION_MODIFY, false);
    if (!rc && context->associated) rc = context_quota(context, false);
    if (!rc) context->associated = false;
    if (!rc && context->station_active) {
        rc = context_station(context, true, true);
        const struct iwm_tx_path_flush_cmd_v1 flush = {
            .queues_ctl = 1u << context->queue, .flush_ctl = IWM_DUMP_TX_FIFO_FLUSH,
        };
        if (!rc) rc = context_command(context, IWM_TXPATH_FLUSH, &flush, sizeof(flush));
        struct iwl9000_transport *transport = context->transport;
        unsigned pool = transport->command_queue == IWM_DQA_CMD_QUEUE ?
                        context->queue - IWM_DQA_MIN_MGMT_QUEUE : context->queue;
        uint64_t start = transport->ops->now_us(transport->context);
        while (!rc && transport->tx_queued[pool]) {
            rc = iwl9000_transport_receive(transport, 32);
            if (rc >= 0) rc = 0;
            if (!rc && transport->ops->now_us(transport->context) - start >= 2000000) rc = -ETIMEDOUT;
            if (!rc && transport->tx_queued[pool]) rc = transport->ops->wait_us(transport->context, 1000);
        }
        const struct iwm_rm_sta_cmd remove = {.sta_id = IWL9000_AP_STA_ID};
        if (!rc) rc = context_command(context, IWM_REMOVE_STA, &remove, sizeof(remove));
        if (!rc) context->station_active = false;
    }
    if (!rc && context->bound) {
        rc = context_binding(context, IWM_FW_CTXT_ACTION_REMOVE);
        if (!rc) context->bound = false;
    }
    if (!rc && context->mac_active) {
        rc = context_mac(context, IWM_FW_CTXT_ACTION_REMOVE, false);
        if (!rc) context->mac_active = false;
    }
    if (!rc && context->phy_active) {
        rc = context_phy(context, IWM_FW_CTXT_ACTION_REMOVE);
        if (!rc) context->phy_active = false;
    }
    if (!rc) context->transport->tx_basic_rate = 0;
    return rc ? iwl9000_transport_fail(context->transport, rc) : 0;
}

/** @copydoc iwl9000_context_detach */
void iwl9000_context_detach(struct iwl9000_context *context)
{
    if (!context || !context->transport) return;
    struct iwl9000_transport *transport = context->transport;
    if (transport->notification != context_notification || transport->notification_context != context) return;
    transport->notification = context->previous;
    transport->notification_context = context->previous_context;
    context->ready = false;
}
