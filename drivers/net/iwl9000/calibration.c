/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Calibration ABI and Smart FIFO defaults follow OpenBSD iwm's BSD option.
 * See LICENSE.iwm for the original copyright and redistribution conditions.
 */
#include "calibration.h"
#include "transport_internal.h"

/** @brief Stack-retained forwarding state valid throughout serialized waits. */
struct calibration_consumer {
    struct iwl9000_phy_db *database;
    iwl9000_notification_fn previous;
    void *previous_context;
};

/** @brief Record INIT completion, copy one bounded PHY section, or forward the event.
 * @param context Retained calibration consumer. @param event Borrowed RX payload.
 * @return Zero, EBADMSG for an invalid calibration notification, or the previous consumer's errno.
 */
static int calibration_notification(void *context, const struct iwl9000_notification *event)
{
    struct calibration_consumer *consumer = context;
    struct iwl9000_phy_db *database = consumer->database;
    if (event->group || (event->opcode != IWM_CALIB_RES_NOTIF_PHY_DB &&
                         event->opcode != IWM_INIT_COMPLETE_NOTIF))
        return consumer->previous ? consumer->previous(consumer->previous_context, event) : 0;
    if (!(event->queue & 0x80u)) return -EBADMSG;
    if (event->opcode == IWM_INIT_COMPLETE_NOTIF) {
        /* API 46 on AC 9462 can append an opaque word to this signal. */
        if (database->init_complete || (event->size && event->size != sizeof(uint32_t)))
            return -EBADMSG;
        database->init_complete = true;
        return 0;
    }
    struct iwm_calib_res_notif_phy_db header;
    if (event->size < sizeof(header)) return -EBADMSG;
    __builtin_memcpy(&header, event->data, sizeof(header));
    if (!header.length || header.length != event->size - sizeof(header) ||
        header.length > IWL9000_PHY_DATA_MAX)
        return -EBADMSG;
    unsigned index;
    if (header.type == IWM_PHY_DB_CFG || header.type == IWM_PHY_DB_CALIB_NCH) index = header.type - 1;
    else if (header.type == IWM_PHY_DB_CALIB_CHG_PAPD || header.type == IWM_PHY_DB_CALIB_CHG_TXP) {
        uint16_t group;
        if (header.length < sizeof(group)) return -EBADMSG;
        __builtin_memcpy(&group, event->data + sizeof(header), sizeof(group));
        if (group >= IWL9000_PHY_GROUPS) return -EBADMSG;
        index = 2 + group;
        if (header.type == IWM_PHY_DB_CALIB_CHG_TXP) {
            if (header.length < sizeof(struct iwm_phy_db_chg_txp)) return -EBADMSG;
            index += IWL9000_PHY_GROUPS;
        }
    } else return -EBADMSG;
    struct iwl9000_phy_entry *entry = &database->entries[index];
    __builtin_memcpy(entry->data, event->data + sizeof(header), header.length);
    entry->size = header.length;
    database->present |= 1u << index;
    return 0;
}

/** @brief Set unassociated Smart FIFO thresholds before INIT calibration.
 * @param transport Exclusive command-ready INIT transport.
 * @return Zero after firmware acknowledgement or a command errno.
 */
static int smart_fifo_init(struct iwl9000_transport *transport)
{
    struct iwm_sf_cfg_cmd command = {
        .state = IWM_SF_INIT_OFF,
        .watermark = {IWM_SF_W_MARK_SCAN, IWM_SF_W_MARK_MIMO2},
    };
    for (unsigned scenario = 0; scenario < IWM_SF_NUM_SCENARIO; ++scenario) {
        for (unsigned timer = 0; timer < IWM_SF_NUM_TIMEOUT_TYPES; ++timer)
            command.long_delay_timeouts[scenario][timer] = IWM_SF_LONG_DELAY_AGING_TIMER;
        command.full_on_timeouts[scenario][0] = IWM_SF_SINGLE_UNICAST_AGING_TIMER_DEF;
        command.full_on_timeouts[scenario][1] = IWM_SF_SINGLE_UNICAST_IDLE_TIMER_DEF;
    }
    return iwl9000_transport_command(transport, IWM_REPLY_SF_CFG_CMD, 0, 0,
                                     &command, sizeof(command), NULL, 0, NULL);
}

/** @brief Apply the checked TX antenna mask to the current image.
 * @param transport Exclusive command-ready transport. @param nvm Checked limits.
 * @return Zero or firmware/transport errno.
 */
static int configure_antennas(struct iwl9000_transport *transport, const struct iwl9000_nvm *nvm)
{
    const struct iwm_tx_ant_cfg_cmd antennas = {.valid = nvm->tx_antennas};
    return iwl9000_transport_command(transport, IWM_TX_ANT_CONFIGURATION_CMD, 0, 0,
                                     &antennas, sizeof(antennas), NULL, 0, NULL);
}

/** @brief Trigger PHY work after all image-specific prerequisites are installed.
 * @param transport Exclusive running transport. @param firmware Retained metadata.
 * @param image Selected and checked running image. @return Zero or command errno.
 */
static int configure_triggers(struct iwl9000_transport *transport,
                               const struct iwl9000_firmware *firmware,
                               enum iwl9000_image_type image)
{
    const struct iwm_phy_cfg_cmd phy = {
        .phy_cfg = firmware->phy_config,
        .calib_control = {
            .flow_trigger = firmware->calibration[image].flow,
            .event_trigger = firmware->calibration[image].event,
        },
    };
    return iwl9000_transport_command(transport, IWM_PHY_CONFIGURATION_CMD, 0, 0,
                                     &phy, sizeof(phy), NULL, 0, NULL);
}

/** @copydoc iwl9000_phy_configure */
int iwl9000_phy_configure(struct iwl9000_transport *transport,
                          const struct iwl9000_firmware *firmware,
                          const struct iwl9000_nvm *nvm, enum iwl9000_image_type image)
{
    if (!transport || !firmware || !nvm || !nvm->tx_antennas ||
        (unsigned)image >= IWL9000_IMAGE_COUNT || transport->image_type != image)
        return -EINVAL;
    int rc = configure_antennas(transport, nvm);
    if (!rc) rc = configure_triggers(transport, firmware, image);
    return rc;
}

/** @copydoc iwl9000_phy_runtime */
int iwl9000_phy_runtime(struct iwl9000_transport *transport,
                         const struct iwl9000_firmware *firmware,
                         const struct iwl9000_nvm *nvm,
                         const struct iwl9000_phy_db *database)
{
    if (!transport || !firmware || !nvm || !nvm->tx_antennas || !database ||
        transport->image_type != IWL9000_IMAGE_RUNTIME)
        return -EINVAL;
    if (!database->ready) return -ENODATA;
    int rc = configure_antennas(transport, nvm);
    if (!rc) rc = iwl9000_phy_db_replay(transport, database);
    if (!rc) rc = configure_triggers(transport, firmware, IWL9000_IMAGE_RUNTIME);
    return rc;
}

/** @copydoc iwl9000_calibrate */
int iwl9000_calibrate(struct iwl9000_transport *transport,
                       const struct iwl9000_firmware *firmware,
                       const struct iwl9000_nvm *nvm, struct iwl9000_phy_db *database)
{
    if (!transport || !transport->ops || !firmware || !nvm || !database) return -EINVAL;
    if (transport->state != IWL9000_TRANSPORT_ALIVE || !transport->commands_ready) return -ENETDOWN;
    if (transport->image_type != IWL9000_IMAGE_INIT) return -EINVAL;
    __builtin_memset(database, 0, sizeof(*database));
    struct calibration_consumer consumer = {
        .database = database, .previous = transport->notification,
        .previous_context = transport->notification_context,
    };
    transport->notification = calibration_notification;
    transport->notification_context = &consumer;
    int rc = smart_fifo_init(transport);
    if (!rc) rc = iwl9000_phy_configure(transport, firmware, nvm, IWL9000_IMAGE_INIT);
    uint64_t start = transport->ops->now_us(transport->context);
    const uint32_t required = 3u | (1u << 2) | (1u << (2 + IWL9000_PHY_GROUPS));
    while (!rc && !(database->init_complete && (database->present & required) == required)) {
        (void)iwl9000_transport_interrupt(transport);
        rc = iwl9000_transport_error(transport);
        if (!rc) {
            int received = iwl9000_transport_receive(transport, 32);
            if (received < 0) rc = received;
        }
        if (rc || (database->init_complete && (database->present & required) == required)) break;
        if (transport->ops->now_us(transport->context) - start >= 2000000) rc = -ETIMEDOUT;
        if (!rc) {
            iwl9000_transport_interrupt_arm(transport);
            rc = transport->ops->wait_us(transport->context, 1000);
        }
    }
    transport->notification = consumer.previous;
    transport->notification_context = consumer.previous_context;
    if (rc) return iwl9000_transport_fail(transport, rc);
    database->ready = true;
    return 0;
}

/** @copydoc iwl9000_phy_db_replay */
int iwl9000_phy_db_replay(struct iwl9000_transport *transport,
                         const struct iwl9000_phy_db *database)
{
    if (!transport || !database) return -EINVAL;
    if (!database->ready) return -ENODATA;
    if (transport->image_type != IWL9000_IMAGE_RUNTIME) return -EINVAL;
    uint8_t *bytes = transport->control_scratch;
    for (unsigned i = 0; i < IWL9000_PHY_ENTRIES; ++i) {
        if (!(database->present & (1u << i))) continue;
        const struct iwl9000_phy_entry *entry = &database->entries[i];
        if (!entry->size || entry->size > IWL9000_PHY_DATA_MAX) return -EBADMSG;
        const struct iwm_phy_db_cmd header = {
            .type = i < 2 ? i + 1 : i < 2 + IWL9000_PHY_GROUPS ?
                                   IWM_PHY_DB_CALIB_CHG_PAPD : IWM_PHY_DB_CALIB_CHG_TXP,
            .length = entry->size,
        };
        __builtin_memcpy(bytes, &header, sizeof(header));
        __builtin_memcpy(bytes + sizeof(header), entry->data, entry->size);
        int rc = iwl9000_transport_command(transport, IWM_PHY_DB_CMD, 0, 0,
                                           bytes, sizeof(header) + entry->size, NULL, 0, NULL);
        if (rc) return rc;
    }
    return 0;
}
