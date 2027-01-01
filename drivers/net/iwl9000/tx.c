/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* API-46 TX descriptor and scheduler layouts follow OpenBSD iwm. See LICENSE.iwm. */
#include "transport_internal.h"

#define IWL9000_TX_TB0_BYTES 16u
#define IWL9000_TX_SCHED_OVERHEAD (IWM_TX_CRC_SIZE + IWM_TX_DELIMITER_SIZE)

_Static_assert(sizeof(struct iwm_tx_cmd) == 56, "API-46 TX command layout");
_Static_assert(sizeof(struct iwm_tx_resp) == 40, "API-46 TX response layout");
_Static_assert(IWL9000_TX_SLOT_SIZE == IWL9000_PAGE_SIZE, "one aligned TX frame per DMA page");

/** @brief Map one supported client queue to its retained frame pool.
 * @param t Runtime transport with selected command scheduler.
 * @param queue Firmware queue number.
 * @return Pool index zero through three, or -1 for a non-client queue.
 */
static int tx_pool_index(const struct iwl9000_transport *t, uint8_t queue)
{
    if (t->command_queue == IWM_DQA_CMD_QUEUE) {
        if (queue < IWM_DQA_MIN_MGMT_QUEUE || queue > IWM_DQA_MAX_MGMT_QUEUE) return -1;
        return queue - IWM_DQA_MIN_MGMT_QUEUE;
    }
    return queue < IWL9000_TX_DATA_QUEUES ? queue : -1;
}

/** @brief Validate the supported three/four-address 802.11 frame header.
 * @param frame Complete borrowed MPDU. @param length Exact frame bytes.
 * @param out_header Receives header bytes including optional QoS/HT control.
 * @param out_qos Receives whether the header carries a QoS control field.
 * @return Zero or EBADMSG for a truncated header, EOPNOTSUPP for unsupported
 * control or QoS frames.
 */
static int tx_header_length(const uint8_t *frame, uint16_t length,
                            uint16_t *out_header, bool *out_qos)
{
    if (length < sizeof(struct ieee80211_frame)) return -EBADMSG;
    uint8_t type = frame[0] & 0x0cu;
    if (type != 0 && type != 0x08) return -EOPNOTSUPP;
    uint16_t header = sizeof(struct ieee80211_frame);
    bool qos = type == 0x08 && (frame[0] & 0x80u);
    if (qos) return -EOPNOTSUPP;
    if (type == 0x08 && (frame[1] & 3u) == 3u) header += 6;
    if (length < header) return -EBADMSG;
    *out_header = header;
    *out_qos = qos;
    return 0;
}

/** @brief Update one host-resident scheduler byte count for an occupied TFD.
 * @param t Exclusive transport. @param queue Firmware data queue.
 * @param index Ring index. @param length On-air MPDU bytes before FCS.
 */
static void tx_scheduler_set(struct iwl9000_transport *t, uint8_t queue,
                             uint8_t index, uint16_t length)
{
    uint32_t byte_count = length + IWL9000_TX_SCHED_OVERHEAD;
    if (t->dword_bytecounts) byte_count = (byte_count + 3u) / 4u;
    uint16_t encoded = (uint16_t)((uint32_t)t->tx_queue_station[queue] << 12 | byte_count);
    struct iwm_agn_scd_bc_tbl *tables = (struct iwm_agn_scd_bc_tbl *)t->scheduler.data;
    tables[queue].tfd_offset[index] = encoded;
    if (index < IWM_TFD_QUEUE_SIZE_BC_DUP)
        tables[queue].tfd_offset[IWL9000_TX_COUNT + index] = encoded;
}

/** @brief Restore one completed scheduler slot to its empty byte count.
 * @param t Exclusive transport. @param queue Firmware data queue.
 * @param index Retired ring index.
 */
static void tx_scheduler_reset(struct iwl9000_transport *t, uint8_t queue, uint8_t index)
{
    uint16_t encoded = (uint16_t)((uint32_t)t->tx_queue_station[queue] << 12 | 1u);
    struct iwm_agn_scd_bc_tbl *tables = (struct iwm_agn_scd_bc_tbl *)t->scheduler.data;
    tables[queue].tfd_offset[index] = encoded;
    if (index < IWM_TFD_QUEUE_SIZE_BC_DUP)
        tables[queue].tfd_offset[IWL9000_TX_COUNT + index] = encoded;
}

/** @brief Queue a plain or hardware-CCMP MPDU with exact scheduler accounting.
 * @param t Runtime transport. @param queue Enabled client queue.
 * @param frame_data Complete borrowed frame. @param length Frame bytes before MIC.
 * @param key Optional sixteen-byte hardware key, required for a protected frame.
 * @return Zero or validation, queue or transport errno. Copies input before return.
 * The worker-owned basic-rate override applies to management and group frames.
 * Unicast data retries can reach every entry in the negotiated legacy table.
 */
static int tx_transmit(struct iwl9000_transport *t, uint8_t queue,
                         const void *frame_data, uint16_t length, const uint8_t *key)
{
    if (!t || !t->ops || !frame_data) return -EINVAL;
    if (length > IWL9000_TX_FRAME_MAX) return -EMSGSIZE;
    uint16_t header_length = 0;
    bool qos = false;
    int rc = tx_header_length(frame_data, length, &header_length, &qos);
    if (rc) return rc;
    const uint8_t *frame = frame_data;
    if (!!(frame[1] & 0x40u) != !!key) return -EACCES;
    if (key && (length < header_length + 8 || (frame[4] & 1u) ||
        (frame[1] & 3u) == 3 || frame[header_length + 2] || frame[header_length + 3] != 0x20))
        return -EINVAL;
    if (t->state != IWL9000_TRANSPORT_ALIVE || !t->commands_ready ||
        t->image_type != IWL9000_IMAGE_RUNTIME)
        return -ENETDOWN;
    rc = iwl9000_transport_error(t);
    if (rc) return rc;
    int pool = tx_pool_index(t, queue);
    if (pool < 0) return -EINVAL;
    if (!(t->enabled_queues & (1u << queue))) return -ENETDOWN;

    uint64_t flags;
    kernel_spin_lock_irqsave(&t->tx_lock, &flags);
    if (t->tx_queued[pool] >= IWL9000_TX_COUNT - 1u) {
        kernel_spin_unlock_irqrestore(&t->tx_lock, flags);
        return -EAGAIN;
    }
    uint8_t index = (uint8_t)t->tx_producer[pool];
    if (t->tx_busy[pool][index]) {
        kernel_spin_unlock_irqrestore(&t->tx_lock, flags);
        return iwl9000_transport_fail(t, -EBADMSG);
    }

    struct iwl9000_dma *pool_dma = &t->tx_data[pool];
    uint8_t *slot = pool_dma->data + (uint32_t)index * IWL9000_TX_SLOT_SIZE;
    uint64_t address = pool_dma->address + (uint32_t)index * IWL9000_TX_SLOT_SIZE;
    __builtin_memset(slot, 0, IWL9000_TX_SLOT_SIZE);
    struct iwm_cmd_header *header = (struct iwm_cmd_header *)slot;
    header->code = IWM_TX_CMD;
    header->idx = index;
    header->qid = queue;
    struct iwm_tx_cmd *command = (struct iwm_tx_cmd *)(slot + sizeof(*header));
    uint16_t padding = header_length & 3u ? 4u - (header_length & 3u) : 0;
    bool basic_rate = t->tx_basic_rate && ((frame[0] & 0x0cu) == 0 || (frame[4] & 1u));
    uint32_t tx_flags = IWM_TX_CMD_FLG_BT_DIS;
    if (basic_rate) command->rate_n_flags = t->tx_basic_rate;
    else tx_flags |= IWM_TX_CMD_FLG_STA_RATE;
    if (!(((const uint8_t *)frame_data)[4] & 1u))
        tx_flags |= IWM_TX_CMD_FLG_ACK;
    if (!qos) tx_flags |= IWM_TX_CMD_FLG_SEQ_CTL;
    if (padding) tx_flags |= IWM_TX_CMD_FLG_MH_PAD;
    command->len = length;
    command->tx_flags = tx_flags;
    command->sta_id = t->tx_queue_station[queue];
    if (key) {
        command->sec_ctl = IWM_TX_CMD_SEC_CCM;
        __builtin_memcpy(command->key, key, sizeof(command->key));
    }
    command->rts_retry_limit = IWM_RTS_DFAULT_RETRY_LIMIT;
    command->data_retry_limit = basic_rate || (frame[0] & 0x0cu) == 0 ?
                                 IWM_MGMT_DFAULT_RETRY_LIMIT : IWM_DEFAULT_TX_RETRY;
    command->tid_tspec = (((const uint8_t *)frame_data)[0] & 0x0cu) == 0 ?
                         IWM_MAX_TID_COUNT : IWM_TID_NON_QOS;
    command->life_time = IWM_TX_CMD_LIFE_TIME_INFINITE;
    uint64_t scratch = address + sizeof(*header) + offsetof(struct iwm_tx_cmd, scratch);
    command->dram_lsb_ptr = (uint32_t)scratch;
    command->dram_msb_ptr = (uint8_t)(scratch >> 32);
    uint8_t *wire_frame = command->payload;
    __builtin_memcpy(wire_frame, frame_data, header_length);
    __builtin_memset(wire_frame + header_length, 0, padding);
    __builtin_memcpy(wire_frame + header_length + padding,
                     (const uint8_t *)frame_data + header_length, length - header_length);

    uint32_t total = sizeof(*header) + sizeof(*command) + header_length + padding +
                     length - header_length;
    struct iwm_tfd *descriptors = (struct iwm_tfd *)t->tx_descriptors[queue].data;
    struct iwm_tfd *descriptor = &descriptors[index];
    __builtin_memset(descriptor, 0, sizeof(*descriptor));
    descriptor->num_tbs = 2;
    descriptor->tbs[0].lo = (uint32_t)address;
    descriptor->tbs[0].hi_n_len = (uint16_t)((address >> 32) | (IWL9000_TX_TB0_BYTES << 4));
    descriptor->tbs[1].lo = (uint32_t)(address + IWL9000_TX_TB0_BYTES);
    descriptor->tbs[1].hi_n_len = (uint16_t)(((address + IWL9000_TX_TB0_BYTES) >> 32) |
                                              ((total - IWL9000_TX_TB0_BYTES) << 4));
    tx_scheduler_set(t, queue, index, length + (key ? 8u : 0u));
    t->tx_busy[pool][index] = 1;
    ++t->tx_queued[pool];
    t->tx_producer[pool] = (uint8_t)(index + 1u);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    iwl9000_write(t, IWM_HBUS_TARG_WRPTR, (uint32_t)queue << 8 | t->tx_producer[pool]);
    kernel_spin_unlock_irqrestore(&t->tx_lock, flags);
    return 0;
}

/** @copydoc iwl9000_transport_transmit */
int iwl9000_transport_transmit(struct iwl9000_transport *t, uint8_t queue,
                               const void *frame, uint16_t length)
{
    return tx_transmit(t, queue, frame, length, NULL);
}

/** @copydoc iwl9000_transport_transmit_ccmp */
int iwl9000_transport_transmit_ccmp(struct iwl9000_transport *t, uint8_t queue,
                                    const void *frame, uint16_t length, const uint8_t key[16])
{
    if (!key) return -EINVAL;
    return tx_transmit(t, queue, frame, length, key);
}

/** @copydoc iwl9000_transport_tx_complete */
int iwl9000_transport_tx_complete(struct iwl9000_transport *t,
                                  const struct iwl9000_notification *event)
{
    if (!t || !event || (!event->data && event->size)) return -EINVAL;
    if (event->group || event->opcode != IWM_TX_CMD || event->queue >= IWL9000_TX_QUEUES ||
        !(t->enabled_queues & (1u << event->queue)))
        return 0;
    if (event->size != sizeof(struct iwm_tx_resp) + sizeof(uint32_t)) return -EBADMSG;
    struct iwm_tx_resp response;
    __builtin_memcpy(&response, event->data, sizeof(response));
    if (response.frame_count != 1) return -EBADMSG;
    /* Linux iwl_mvm_rx_tx_cmd_single() takes queue/index from the RX header
     * and reclaims through the trailing SCD SSN. The per-frame aggregation
     * sequence is not a queue/index echo for a non-aggregated TX response.
     */
    uint32_t scheduler_sequence = iwl9000_get_le32(event->data + sizeof(response));
    uint8_t completed_index = (uint8_t)(scheduler_sequence & 0xffu);
    uint64_t flags;
    kernel_spin_lock_irqsave(&t->tx_lock, &flags);
    int pool = tx_pool_index(t, event->queue);
    if (pool < 0 || !t->tx_busy[pool][event->index]) {
        kernel_spin_unlock_irqrestore(&t->tx_lock, flags);
        return -EBADMSG;
    }
    uint8_t first = (uint8_t)t->tx_consumer[pool];
    uint16_t advance = (uint8_t)(completed_index - first);
    uint16_t response_offset = (uint8_t)(event->index - first);
    if (!advance || advance > t->tx_queued[pool] || response_offset >= advance) {
        kernel_spin_unlock_irqrestore(&t->tx_lock, flags);
        return -EBADMSG;
    }
    for (uint16_t offset = 0; offset < advance; ++offset) {
        uint8_t index = (uint8_t)(first + offset);
        if (!t->tx_busy[pool][index]) {
            kernel_spin_unlock_irqrestore(&t->tx_lock, flags);
            return -EBADMSG;
        }
    }
    for (uint16_t offset = 0; offset < advance; ++offset) {
        uint8_t index = (uint8_t)(first + offset);
        uint8_t *slot = t->tx_data[pool].data + (uint32_t)index * IWL9000_TX_SLOT_SIZE;
        __builtin_memset(slot, 0, IWL9000_TX_SLOT_SIZE);
        tx_scheduler_reset(t, event->queue, index);
        t->tx_busy[pool][index] = 0;
        --t->tx_queued[pool];
    }
    t->tx_consumer[pool] = completed_index;
    uint16_t status = response.status.status & IWM_TX_STATUS_MSK;
    if (status != IWM_TX_STATUS_SUCCESS && status != IWM_TX_STATUS_DIRECT_DONE) ++t->tx_failed;
    kernel_spin_unlock_irqrestore(&t->tx_lock, flags);
    return 1;
}
