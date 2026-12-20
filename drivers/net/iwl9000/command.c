/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Command scheduler programming follows OpenBSD iwm's BSD-licensed sequence.
 * See LICENSE.iwm for copyright, redistribution and warranty notices.
 */
#include "transport_internal.h"

/** @brief Clear checked scheduler SRAM words through the auto-increment window.
 * @param t Exclusive transport with NIC access. @param address Aligned address.
 * @param count Word count, validated against the ALIVE scheduler extent.
 */
static void scheduler_clear(struct iwl9000_transport *t, uint32_t address, uint32_t count)
{
    iwl9000_write(t, IWM_HBUS_TARG_MEM_WADDR, address);
    for (uint32_t i = 0; i < count; ++i) iwl9000_write(t, IWM_HBUS_TARG_MEM_WDAT, 0);
}

/** @brief Configure an empty non-aggregated scheduler queue under NIC access.
 * @param t Exclusive transport holding the NIC. @param queue Checked queue.
 * @param fifo Checked firmware FIFO. Resets read/write indices to zero.
 */
static void scheduler_enable(struct iwl9000_transport *t, uint8_t queue, uint8_t fifo)
{
    iwl9000_write(t, IWM_HBUS_TARG_WRPTR, (uint32_t)queue << 8);
    iwl9000_prph_write(t, IWM_SCD_QUEUE_STATUS_BITS(queue), 1u << IWM_SCD_QUEUE_STTS_REG_POS_SCD_ACT_EN);
    uint32_t aggregation = iwl9000_prph_read(t, IWM_SCD_AGGR_SEL);
    iwl9000_prph_write(t, IWM_SCD_AGGR_SEL, aggregation & ~(1u << queue));
    iwl9000_prph_write(t, IWM_SCD_QUEUE_RDPTR(queue), 0);
    scheduler_clear(t, t->scheduler_base + IWM_SCD_CONTEXT_QUEUE_OFFSET(queue), 1);
    iwl9000_write(t, IWM_HBUS_TARG_MEM_WDAT,
                    IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_WIN_SIZE_POS |
                    IWM_FRAME_LIMIT << IWM_SCD_QUEUE_CTX_REG2_FRAME_LIMIT_POS);
    iwl9000_prph_write(t, IWM_SCD_QUEUE_STATUS_BITS(queue),
                        1u << IWM_SCD_QUEUE_STTS_REG_POS_ACTIVE |
                        (uint32_t)fifo << IWM_SCD_QUEUE_STTS_REG_POS_TXF |
                        1u << IWM_SCD_QUEUE_STTS_REG_POS_WSL | IWM_SCD_QUEUE_STTS_REG_MSK);
    if (queue == t->command_queue) {
        uint32_t enabled = iwl9000_prph_read(t, IWM_SCD_EN_CTRL);
        iwl9000_prph_write(t, IWM_SCD_EN_CTRL, enabled | (1u << queue));
    }
}

/** @copydoc iwl9000_transport_start_commands */
int iwl9000_transport_start_commands(struct iwl9000_transport *t,
                                    const struct iwl9000_firmware *firmware)
{
    if (!t || !t->ops || !firmware) return -EINVAL;
    if (t->state != IWL9000_TRANSPORT_ALIVE || !t->dma_started) return -ENETDOWN;
    if (t->commands_ready) return -EALREADY;
    int rc = iwl9000_nic_acquire(t);
    if (rc) return iwl9000_transport_fail(t, rc);
    t->command_queue = iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_DQA_SUPPORT) ?
                        IWM_DQA_CMD_QUEUE : IWM_CMD_QUEUE;
    t->dword_bytecounts = firmware->flags & IWM_UCODE_TLV_FLAGS_DW_BC_TABLE;
    t->command_next = 0;
    __builtin_memset(t->scheduler.data, 0, t->scheduler.size);
    scheduler_clear(t, t->scheduler_base + IWM_SCD_CONTEXT_MEM_LOWER_BOUND,
                      (IWM_SCD_TRANS_TBL_MEM_UPPER_BOUND - IWM_SCD_CONTEXT_MEM_LOWER_BOUND) / 4);
    iwl9000_prph_write(t, IWM_SCD_DRAM_BASE_ADDR, (uint32_t)(t->scheduler.address >> 10));
    iwl9000_prph_write(t, IWM_SCD_CHAINEXT_EN, 0);
    scheduler_enable(t, t->command_queue, IWM_TX_FIFO_CMD);
    iwl9000_prph_write(t, IWM_SCD_TXFACT, 0xff);
    for (unsigned channel = 0; channel < IWM_FH_TCSR_CHNL_NUM; ++channel)
        iwl9000_write(t, IWM_FH_TCSR_CHNL_TX_CONFIG_REG(channel),
                        IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
                        IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_ENABLE);
    iwl9000_modify(t, IWM_FH_TX_CHICKEN_BITS_REG, 0, IWM_FH_TX_CHICKEN_BITS_SCD_AUTO_RETRY_EN);
    iwl9000_nic_release(t);
    t->commands_ready = true;
    t->enabled_queues = 1u << t->command_queue;
    return 0;
}

/** @copydoc iwl9000_transport_enable_queue */
int iwl9000_transport_enable_queue(struct iwl9000_transport *t,
                                    const struct iwl9000_firmware *firmware,
                                    uint8_t queue, uint8_t fifo, uint8_t station, uint8_t tid)
{
    if (!t || !t->ops || !firmware || queue >= IWL9000_TX_QUEUES ||
        fifo > IWM_TX_FIFO_CMD || station >= IWM_STATION_COUNT || tid > IWM_MAX_TID_COUNT)
        return -EINVAL;
    int rc = iwl9000_transport_error(t);
    if (rc) return rc;
    if (!t->commands_ready || t->state != IWL9000_TRANSPORT_ALIVE ||
        t->image_type != IWL9000_IMAGE_RUNTIME)
        return -ENETDOWN;
    if (t->enabled_queues & (1u << queue)) return -EALREADY;
    if (iwl9000_firmware_capability(firmware, IWM_UCODE_TLV_CAPA_DQA_SUPPORT)) {
        const struct iwm_scd_txq_cfg_cmd command = {
            .sta_id = station, .tid = tid, .scd_queue = queue, .enable = 1,
            .tx_fifo = fifo, .window = IWM_FRAME_LIMIT,
        };
        struct iwm_scd_txq_cfg_rsp response;
        uint32_t length = 0;
        iwl9000_write(t, IWM_HBUS_TARG_WRPTR, (uint32_t)queue << 8);
        rc = iwl9000_transport_command(t, IWM_SCD_QUEUE_CFG, 0, 0, &command, sizeof(command),
                                         &response, sizeof(response), &length);
        if (!rc && length && (length != sizeof(response) || response.token ||
            response.sta_id != station || response.tid != tid || response.scd_queue != queue))
            rc = iwl9000_transport_fail(t, -EBADMSG);
        if (rc == -EMSGSIZE) rc = iwl9000_transport_fail(t, -EBADMSG);
    } else {
        rc = iwl9000_nic_acquire(t);
        if (!rc) {
            scheduler_enable(t, queue, fifo);
            iwl9000_nic_release(t);
        }
    }
    if (!rc) {
        t->tx_queue_station[queue] = station;
        t->enabled_queues |= 1u << queue;
    }
    return rc;
}

/** @copydoc iwl9000_command_response */
int iwl9000_command_response(struct iwl9000_transport *t,
                             const struct iwl9000_notification *notification)
{
    if ((notification->queue & 0x80u) || notification->queue != t->command_queue) return 0;
    if (!t->command.active || t->command.done || notification->index != t->command.index)
        return -EBADMSG;
    bool failed = notification->group & IWM_CMD_FAILED_MSK;
    if (!failed && (notification->opcode != t->command.opcode || notification->group != t->command.group))
        return -EBADMSG;
    t->command.length = notification->size;
    if (failed) t->command.error = -EIO;
    else if (t->command.capacity && notification->size > t->command.capacity)
        t->command.error = -EMSGSIZE;
    else if (t->command.capacity)
        __builtin_memcpy(t->command.response, notification->data, notification->size);
    t->command.done = true;
    return 1;
}

/** @copydoc iwl9000_transport_command */
int iwl9000_transport_command(struct iwl9000_transport *t,
                              uint8_t opcode, uint8_t group, uint8_t version,
                              const void *data, uint32_t size, void *response,
                              uint32_t capacity, uint32_t *out_size)
{
    if (out_size) *out_size = 0;
    if (!t || !t->ops || (!data && size) || (!response && capacity) || (!group && version))
        return -EINVAL;
    if (size > IWL9000_COMMAND_MAX) return -EMSGSIZE;
    int rc = iwl9000_transport_error(t);
    if (rc) return rc;
    if (!t->commands_ready || t->state != IWL9000_TRANSPORT_ALIVE) return -ENETDOWN;
    if (t->command.active) return -EBUSY;
    uint8_t index = t->command_next;
    t->command.opcode = opcode;
    t->command.group = group;
    t->command.index = index;
    t->command.active = true;
    t->command.done = false;
    t->command.error = 0;
    t->command.response = response;
    t->command.capacity = capacity;
    t->command.length = 0;
    uint8_t *bytes = t->command_data.data;
    __builtin_memset(bytes, 0, t->command_data.size);
    bytes[0] = opcode;
    bytes[1] = group;
    bytes[2] = index;
    bytes[3] = t->command_queue;
    uint32_t header_size = sizeof(struct iwm_cmd_header);
    if (group) {
        uint16_t length = (uint16_t)size;
        __builtin_memcpy(bytes + 4, &length, sizeof(length));
        bytes[7] = version;
        header_size = sizeof(struct iwm_cmd_header_wide);
    }
    if (size) __builtin_memcpy(bytes + header_size, data, size);
    struct iwm_tfd *descriptors = (struct iwm_tfd *)t->tx_descriptors[t->command_queue].data;
    struct iwm_tfd *descriptor = &descriptors[index];
    __builtin_memset(descriptor, 0, sizeof(*descriptor));
    descriptor->num_tbs = 1;
    descriptor->tbs[0].lo = (uint32_t)t->command_data.address;
    descriptor->tbs[0].hi_n_len = (uint16_t)((t->command_data.address >> 32) | ((header_size + size) << 4));
    struct iwm_agn_scd_bc_tbl *scheduler = (struct iwm_agn_scd_bc_tbl *)t->scheduler.data;
    uint16_t byte_count = t->dword_bytecounts ? 2 : 8;
    scheduler[t->command_queue].tfd_offset[index] = byte_count;
    if (index < IWM_TFD_QUEUE_SIZE_BC_DUP)
        scheduler[t->command_queue].tfd_offset[IWL9000_TX_COUNT + index] = byte_count;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    ++t->command_next;
    iwl9000_write(t, IWM_HBUS_TARG_WRPTR, (uint32_t)t->command_queue << 8 | t->command_next);
    uint64_t start = t->ops->now_us(t->context);
    while (!t->command.done) {
        (void)iwl9000_transport_interrupt(t);
        rc = iwl9000_transport_error(t);
        if (!rc) {
            int received = iwl9000_transport_receive(t, 32);
            if (received < 0) rc = received;
        }
        if (rc || t->command.done) break;
        if (t->ops->now_us(t->context) - start >= 1000000) rc = -ETIMEDOUT;
        if (!rc) {
            iwl9000_transport_interrupt_arm(t);
            rc = t->ops->wait_us(t->context, 1000);
        }
        if (rc) break;
    }
    if (rc) iwl9000_transport_fail(t, rc);
    else {
        if (out_size) *out_size = t->command.length;
        rc = t->command.error;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        __builtin_memset(bytes, 0, t->command_data.size);
    }
    t->command.active = false;
    t->command.response = NULL;
    t->command.capacity = 0;
    return rc;
}
