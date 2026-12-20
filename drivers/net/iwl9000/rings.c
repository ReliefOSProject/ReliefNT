/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Adapted from OpenBSD iwm's BSD-licensed hardware initialization sequence.
 * See LICENSE.iwm for copyright, redistribution and warranty notices.
 */
#include "transport_internal.h"

enum { RX_HOST, RX_PENDING, RX_DEVICE };

_Static_assert(sizeof(struct iwm_tfd) == 128, "Intel 9000 TFD layout");
_Static_assert(sizeof(struct iwm_agn_scd_bc_tbl) == 640, "Intel scheduler byte counts");
_Static_assert(sizeof(struct iwm_alive_resp_v3) == 68, "API-46 ALIVE v3 layout");
_Static_assert(IWL9000_RX_COUNT * sizeof(uint64_t) == IWL9000_PAGE_SIZE, "MQ free ring page");

/** @brief Write an indirect 64-bit address while holding exclusive MAC access.
 * @param t Exclusive transport. @param reg Low peripheral address register.
 * @param address Validated coherent physical address.
 */
static void prph_address(struct iwl9000_transport *t, uint32_t reg, uint64_t address)
{
    iwl9000_prph_write(t, reg, (uint32_t)address);
    iwl9000_prph_write(t, reg + 4, (uint32_t)(address >> 32));
}

/** @brief Publish descriptors to MQ RX in hardware-required groups of eight.
 * @param t Exclusive transport. Buffers transition from pending to device-owned
 * before the MMIO doorbell, preserving duplicate-completion detection.
 */
static void rx_publish(struct iwl9000_transport *t)
{
    uint16_t published = t->rx_write & ~7u;
    if (published == t->rx_published) return;
    const uint64_t *descriptors = (const uint64_t *)t->rx_free.data;
    while (t->rx_published != published) {
        uint32_t id = descriptors[t->rx_published] & 0xfffu;
        t->rx_ownership[id - 1] = RX_DEVICE;
        t->rx_published = (t->rx_published + 1) % IWL9000_RX_COUNT;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    iwl9000_write(t, IWM_RFH_Q0_FRBDCB_WIDX_TRG, published);
}

/** @copydoc iwl9000_rings_program */
int iwl9000_rings_program(struct iwl9000_transport *t)
{
    __builtin_memset(t->rx_free.data, 0, t->rx_free.size);
    __builtin_memset(t->rx_used.data, 0, t->rx_used.size);
    __builtin_memset(t->rx_status.data, 0, t->rx_status.size);
    __builtin_memset(t->rx_ownership, RX_HOST, sizeof(t->rx_ownership));
    t->rx_next = t->rx_write = t->rx_published = 0;
    uint64_t *descriptors = (uint64_t *)t->rx_free.data;
    for (unsigned i = 0; i < IWL9000_RX_POSTED; ++i) {
        __builtin_memset(t->rx_buffers[i].data, 0, IWL9000_PAGE_SIZE);
        descriptors[i] = t->rx_buffers[i].address | (i + 1u);
        t->rx_ownership[i] = RX_PENDING;
    }
    t->rx_write = IWL9000_RX_POSTED;
    int rc = iwl9000_nic_acquire(t);
    if (rc) return rc;
    iwl9000_prph_write(t, IWM_RFH_RXF_DMA_CFG, 0);
    iwl9000_prph_write(t, IWM_RFH_RXF_RXQ_ACTIVE, 0);
    prph_address(t, IWM_RFH_Q0_FRBDCB_BA_LSB, t->rx_free.address);
    prph_address(t, IWM_RFH_Q0_URBDCB_BA_LSB, t->rx_used.address);
    prph_address(t, IWM_RFH_Q0_URBD_STTS_WPTR_LSB, t->rx_status.address);
    iwl9000_prph_write(t, IWM_RFH_Q0_FRBDCB_WIDX, 0);
    iwl9000_prph_write(t, IWM_RFH_Q0_FRBDCB_RIDX, 0);
    iwl9000_prph_write(t, IWM_RFH_Q0_URBDCB_WIDX, 0);
    iwl9000_prph_write(t, IWM_RFH_RXF_DMA_CFG,
                        IWM_RFH_DMA_EN_ENABLE_VAL | IWM_RFH_RXF_DMA_RB_SIZE_4K |
                        IWM_RFH_RXF_DMA_MIN_RB_4_8 | IWM_RFH_RXF_DMA_DROP_TOO_LARGE_MASK |
                        IWM_RFH_RXF_DMA_RBDCB_SIZE_512);
    iwl9000_prph_write(t, IWM_RFH_GEN_CFG,
                        IWM_RFH_GEN_CFG_RFH_DMA_SNOOP | IWM_RFH_GEN_CFG_SERVICE_DMA_SNOOP |
                        IWM_RFH_GEN_CFG_RB_CHUNK_SIZE_64);
    iwl9000_prph_write(t, IWM_RFH_RXF_RXQ_ACTIVE, (1u << 16) | 1u);
    iwl9000_prph_write(t, IWM_SCD_TXFACT, 0);
    iwl9000_write(t, IWM_FH_KW_MEM_ADDR_REG, (uint32_t)(t->keep_warm.address >> 4));
    for (unsigned i = 0; i < IWL9000_TX_QUEUES; ++i) {
        __builtin_memset(t->tx_descriptors[i].data, 0, t->tx_descriptors[i].size);
        iwl9000_write(t, IWM_FH_MEM_CBBC_QUEUE(i), (uint32_t)(t->tx_descriptors[i].address >> 8));
    }
    uint32_t value = iwl9000_prph_read(t, IWM_SCD_GP_CTRL);
    iwl9000_prph_write(t, IWM_SCD_GP_CTRL, value | IWM_SCD_GP_CTRL_AUTO_ACTIVE_MODE |
                        IWM_SCD_GP_CTRL_ENABLE_31_QUEUES);
    iwl9000_nic_release(t);
    t->ops->write8(t->context, IWM_CSR_INT_COALESCING, IWM_HOST_INT_TIMEOUT_DEF);
    rx_publish(t);
    return 0;
}

/** @brief Validate and deliver one firmware notification from an owned RX page.
 * @param t Exclusive transport. @param bytes Checked packet including RX header.
 * @param length Firmware frame length excluding len_n_flags.
 * @return Zero or malformed ALIVE/consumer errno. The payload is borrowed only
 * through this call and no spinlock or DMA-owned page is exposed to consumers.
 */
static int rx_notification(struct iwl9000_transport *t, const uint8_t *bytes, uint32_t length)
{
    struct iwl9000_notification notification = {
        .opcode = bytes[4], .group = bytes[5], .index = bytes[6], .queue = bytes[7],
        .data = bytes + 8, .size = length - sizeof(struct iwm_cmd_header),
    };
    t->last_rx.size = notification.size;
    t->last_rx.opcode = notification.opcode;
    t->last_rx.group = notification.group;
    t->last_rx.queue = notification.queue;
    t->last_rx.index = notification.index;
    t->last_rx.valid = true;
    if (t->commands_ready) {
        int consumed = iwl9000_command_response(t, &notification);
        if (consumed) return consumed < 0 ? consumed : 0;
        consumed = iwl9000_transport_tx_complete(t, &notification);
        if (consumed < 0) return iwl9000_transport_fail(t, consumed);
        if (consumed) return 0;
    }
    if (!notification.group && notification.opcode == IWM_ALIVE) {
        if (notification.size != sizeof(struct iwm_alive_resp_v3) ||
            !(notification.queue & 0x80) || t->alive_received)
            return -EBADMSG;
        struct iwm_alive_resp_v3 alive;
        __builtin_memcpy(&alive, notification.data, sizeof(alive));
        if (alive.status != IWM_ALIVE_STATUS_OK) return -EIO;
        if (!alive.scd_base_ptr || (alive.scd_base_ptr & 3u) ||
            alive.scd_base_ptr > UINT32_MAX - 0x1000u)
            return -EBADMSG;
        t->scheduler_base = alive.scd_base_ptr;
        t->error_table = alive.error_event_table_ptr;
        t->umac_error_table = alive.error_info_addr;
        t->alive_received = true;
    }
    return t->notification ? t->notification(t->notification_context, &notification) : 0;
}

/** @brief Decode bounded, 64-byte-aligned packets in one completed coherent page.
 * @param t Exclusive transport. @param data Page owned by this worker.
 * @return Zero or a checked packet/notification/callback errno.
 */
static int rx_buffer(struct iwl9000_transport *t, const uint8_t *data)
{
    uint32_t position = 0;
    while (IWL9000_PAGE_SIZE - position >= sizeof(struct iwm_rx_packet)) {
        uint32_t word = iwl9000_get_le32(data + position);
        if (!word || word == IWM_FH_RSCSR_FRAME_INVALID) return 0;
        uint32_t length = word & IWM_FH_RSCSR_FRAME_SIZE_MSK;
        if (length < sizeof(struct iwm_cmd_header) ||
            length > IWL9000_PAGE_SIZE - position - sizeof(word))
            return -EBADMSG;
        int rc = rx_notification(t, data + position, length);
        if (rc) return rc;
        position += (sizeof(word) + length + IWM_FH_RSCSR_FRAME_ALIGN - 1u) &
                    ~(IWM_FH_RSCSR_FRAME_ALIGN - 1u);
        if (position > IWL9000_PAGE_SIZE) return 0;
    }
    return 0;
}

/** @copydoc iwl9000_transport_receive */
int iwl9000_transport_receive(struct iwl9000_transport *t, uint32_t budget)
{
    if (!t || !t->ops) return -EINVAL;
    if (!t->dma_started) return -ENETDOWN;
    int rc = iwl9000_transport_error(t);
    if (rc) return rc;
    const uint16_t *status = (const uint16_t *)t->rx_status.data;
    uint16_t end = __atomic_load_n(status, __ATOMIC_ACQUIRE) & (IWL9000_RX_COUNT - 1u);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t completed = 0;
    while (t->rx_next != end && completed < budget) {
        const uint32_t *used = (const uint32_t *)t->rx_used.data;
        uint32_t id = used[t->rx_next] & 0xfffu;
        if (!id || id > IWL9000_RX_POSTED || t->rx_ownership[id - 1u] != RX_DEVICE)
            return iwl9000_transport_fail(t, -EBADMSG);
        uint32_t index = id - 1u;
        t->rx_ownership[index] = RX_HOST;
        struct iwl9000_dma *buffer = &t->rx_buffers[index];
        rc = rx_buffer(t, buffer->data);
        if (rc) return iwl9000_transport_fail(t, rc);
        __builtin_memset(buffer->data, 0, buffer->size);
        uint64_t *descriptors = (uint64_t *)t->rx_free.data;
        descriptors[t->rx_write] = buffer->address | id;
        t->rx_ownership[index] = RX_PENDING;
        t->rx_write = (t->rx_write + 1u) % IWL9000_RX_COUNT;
        t->rx_next = (t->rx_next + 1u) % IWL9000_RX_COUNT;
        ++completed;
        rx_publish(t);
    }
    return (int)completed;
}
